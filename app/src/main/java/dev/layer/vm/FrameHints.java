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
        if (!idle) active += Math.max(0L, duration);
        // Report both normal presented frames AND long continuous busy stretches
        // (e.g. window maximize or heavy redraw) so ADPF does not downclock the
        // VM thread when Touch Boost expires or when a brief HLT occurs mid-frame.
        if (active > 0 && (presented || active >= 33_333_333L)) {
            try {
                session.reportActualWorkDuration(active);
            } catch (RuntimeException unsupported) {
                unavailable = true;
                close();
            }
            active = 0;
        }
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
