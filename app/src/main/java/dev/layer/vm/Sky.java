package dev.layer.vm;

import android.content.Context;
import android.graphics.*;
import android.view.View;
import java.util.concurrent.*;

/** A quiet, stationary backdrop. Each glass surface samples the same field. */
final class Sky extends View {
    private Bitmap field, soft;
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
    private static final ExecutorService render = Executors.newSingleThreadExecutor();
    int palette;
    private int request;
    private final Rect frame = new Rect();

    Sky(Context context, int palette) {
        super(context);
        this.palette = palette;
        setBackgroundColor(0xff0b142c);
    }

    @Override
    protected void onSizeChanged(int w, int h, int prevW, int prevH) {
        refresh();
    }

    void refresh() {
        int w = getWidth(), h = getHeight(), ticket = ++request, tint = palette;
        if (w <= 0 || h <= 0)
            return;
        render.execute(() -> {
            int pw = (int) Math.min(810, Math.max(256, 720.0 * w / h));
            int ph = (int) Math.min(1100, Math.max(280, 740.0 * h / w));
            Bitmap a = ribbons(pw, ph, tint, false), b = ribbons(pw / 3, ph / 3, tint, true);
            post(() -> {
                if (ticket != request)
                    return;
                field = a;
                soft = b;
                invalidate();
                if (getParent() instanceof View)
                    redraw((View) getParent());
            });
        });
    }

    private void redraw(View v) {
        v.invalidate();
        if (v instanceof android.view.ViewGroup) {
            android.view.ViewGroup g = (android.view.ViewGroup) v;
            for (int i = 0; i < g.getChildCount(); i++)
                redraw(g.getChildAt(i));
        }
    }

    static Bitmap ribbons(int w, int h, int choice, boolean diffuse) {
        int[] values = new int[w * h];
        int[] base = choice == 1 ? new int[] {14, 16, 20}
                : choice == 2    ? new int[] {15, 23, 25}
                                 : new int[] {12, 18, 29};
        int[] light = choice == 1 ? new int[] {10, 11, 12}
                : choice == 2     ? new int[] {22, 42, 39}
                                  : new int[] {31, 43, 62};
        for (int j = 0; j < h; j++) {
            double y = (double) j / h;
            for (int i = 0; i < w; i++) {
                double x = (double) i / w;
                double a = x - .91, b = y - .08;
                double glow = 1 / (1 + 2.1 * a * a + 5.7 * b * b);
                double level = glow * .74 + .21 * (1 - y) + .08;
                values[i + w * j] = Color.rgb(base[0] + (int) (light[0] * level),
                        base[1] + (int) (light[1] * level), base[2] + (int) (light[2] * level));
            }
        }
        return Bitmap.createBitmap(values, w, h, Bitmap.Config.ARGB_8888);
    }

    @Override
    protected void onDraw(Canvas c) {
        frame.set(0, 0, getWidth(), getHeight());
        if (field != null)
            c.drawBitmap(field, null, frame, paint);
    }

    void under(Canvas c, View owner, Paint p) {
        if (soft == null)
            return;
        int[] location = new int[2];
        owner.getLocationInWindow(location);
        int x = -location[0], y = -location[1];
        frame.set(x, y, x + getWidth(), y + getHeight());
        c.drawBitmap(soft, null, frame, p);
    }
}
