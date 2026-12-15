package dev.layer.vm;

import java.util.function.IntConsumer;

/** Coordinates use the exact letterbox and pan/zoom transform used for drawing. */
final class Touch {
    static final int NONE = 0, MOUSE = 1, TABLET = 2, DIRECT = 3;
    static final int CONTACT = 1 << 22, RELATIVE = 1 << 23, MASK = 2047;
    private final IntConsumer output;
    private int device;
    private float left, top, width, height;
    private float originX, originY, lastX, lastY;
    private boolean pressing, pending;

    Touch(IntConsumer send) {
        output = send;
    }

    void bounds(float left, float top, float width, float height) {
        this.left = left;
        this.top = top;
        this.width = width;
        this.height = height;
    }

    void setDevice(int type) {
        if (type != device) {
            cancel();
            device = type;
        }
    }

    int device() {
        return device;
    }

    boolean absolute() {
        return device == TABLET || device == DIRECT;
    }

    boolean begin(float x, float y) {
        cancel();
        if (device == NONE || x < left || y < top || x >= left + width || y >= top + height)
            return false;
        lastX = originX = x;
        lastY = originY = y;
        pending = true;
        return true;
    }

    private static int axis(float p, float start, float length) {
        return Math.max(0, Math.min(MASK, (int) ((p - start) * 2048 / length)));
    }

    private void event(float x, float y, boolean down) {
        int flags = Integer.MIN_VALUE | (down ? CONTACT : 0);
        int a, b;
        if (absolute()) {
            a = axis(x, left, width);
            b = axis(y, top, height);
        } else {
            flags |= RELATIVE;
            a = 1024 + Math.round(Math.max(-255, Math.min(255, (x - lastX) * 800 / width)));
            b = 1024 + Math.round(Math.max(-255, Math.min(255, (y - lastY) * 600 / height)));
        }
        output.accept(flags | a | (b << 11));
        lastX = x;
        lastY = y;
        pressing = down;
    }

    // The second finger needs a short window to claim a pinch. Keep the
    // original grace period when already zoomed or adjusting a recent pinch.
    // Include time the DOWN event has already spent waiting on Android.
    long delay(boolean precise, boolean zooming, long elapsedMs) {
        if (!absolute())
            return 400; // relative mode uses long-press for dragging
        if (precise)
            return 0;
        long grace = zooming ? 110L : device == DIRECT ? 32L : 50L;
        return Math.max(0L, grace - Math.max(0L, elapsedMs));
    }

    void hold() {
        if (!pending)
            return;
        pending = false;
        event(originX, originY, true);
    }

    void move(float x, float y, int slop) {
        if (pending) {
            if (Math.abs(x - originX) <= slop && Math.abs(y - originY) <= slop)
                return;
            if (absolute())
                hold();
            else
                pending = false;
        }
        if (pressing || device == MOUSE)
            event(x, y, pressing);
    }

    void finish(float x, float y) {
        if (pending)
            hold();
        if (pressing)
            event(x, y, false);
        pending = false;
    }

    void cancel() {
        if (pressing)
            event(lastX, lastY, false);
        pending = false;
    }
}
