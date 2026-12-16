package dev.layer.vm;

import android.content.Context;
import android.os.PerformanceHintManager;
import java.util.Arrays;

// Instantiated only on API 31+. All calls and teardown stay on the VM thread.
final class FrameHints {
    private static final long TARGET_NS = 16_666_667L;
    private PerformanceHintManager.Session session;
    private int[] threads;
    private boolean unavailable;
    private long active;

    void update(Context context, long handle) {
        if (unavailable) return;
        int[] current = Core.performanceThreads(handle);
        if (Arrays.equals(current, threads)) return;
        close();
        try {
            PerformanceHintManager api = context.getSystemService(PerformanceHintManager.class);
            if (api != null) session = api.createHintSession(current, TARGET_NS);
            if (session == null) {
                unavailable = true;
                return;
            }
            threads = current;
            android.util.Log.i("LayerHints", "Frame workload threads=" + current.length);
        } catch (RuntimeException unsupported) {
            unavailable = true;
            close();
        }
    }

    void sample(long duration, boolean presented, boolean idle) {
        if (session == null) return;
        active += Math.max(0L, duration);
        if (presented && active > 0) {
            try {
                session.reportActualWorkDuration(active);
            } catch (RuntimeException unsupported) {
                unavailable = true;
                close();
            }
        }
        // Don't charge idle sleeps or long stretches without scanout
        // (boot, serial terminal, static desktop) to the following frame.
        if (idle || presented || active >= 250_000_000L) active = 0;
    }

    void close() {
        if (session != null) {
            try { session.close(); } catch (RuntimeException ignored) { }
        }
        session = null;
        threads = null;
        active = 0;
    }
}
