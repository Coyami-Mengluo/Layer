package dev.layer.vm;

/** Instruction cap, accounted in the same units as Core.count(). No catch-up after a pause. */
final class Pacer {
    private final int mips;
    private long next;
    private long wake;
    private long lastFrame, dueFrame, period;

    Pacer(int limit) {
        mips = Math.max(0, Math.min(1000, limit));
    }

    int batch(boolean serial) {
        int normal = serial ? 180000 : 45000;
        return mips == 0 ? normal : Math.min(mips * 6000, normal);
    }

    void reset() {
        next = wake = lastFrame = dueFrame = period = 0;
    }

    // Avoid accumulating one batch of slippage on every presentation.
    // A late VM may drop a frame, but never queues stale frames to catch up.
    boolean frame(long now, boolean video, boolean sleeping, boolean last) {
        long step = video ? 16_666_667L : 33_333_333L;
        if (!last && period == step && now < dueFrame
                && !(sleeping && now - lastFrame >= step * 3 / 4))
            return false;
        if (period != step || now - dueFrame >= step || now < dueFrame - step / 4)
            dueFrame = now;
        lastFrame = now;
        period = step;
        dueFrame += step;
        return true;
    }

    // Target a few milliseconds per call. This bounds input and display
    // latency on slow hosts without flooding JNI on fast ones.
    int adapt(int current, long elapsedNs, boolean video) {
        if (elapsedNs <= 0)
            return current;
        int high = mips == 0 ? 480000 : Math.min(mips * 6000, 480000);
        long target = video ? 1_600_000L : 3_200_000L;
        long estimate = current * target / elapsedNs;
        if (estimate > current * 3L / 4 && estimate < current * 5L / 4)
            return current;
        long nextBatch = (3L * current + Math.min(4L * current, estimate)) / 4;
        if (elapsedNs > 4 * target)
            nextBatch = Math.max(current / 4, estimate);
        return (int) Math.max(1024, Math.min(high, nextBatch));
    }

    // PIT time spent asleep does not count against the CPU cap. Keep the
    // next wake-up anchored to the clock, not to the end of a GPU upload.
    long idle(long start, long now, long ticks, int scale) {
        next = 0;
        if (ticks <= 0) {
            wake = 0;
            return 12_000_000L;
        }
        long interval = Math.min(ticks, 19_090_912L) * 1_000_000_000L / 19_090_912L;
        interval /= scale == 8 || scale == 32 ? scale : 1;
        interval = Math.max(1_000_000L, Math.min(interval, 18_000_000L));
        if (wake == 0 || start - wake > interval || start < wake - interval)
            wake = start;
        wake += interval;
        return Math.max(0L, wake - now);
    }

    void running() {
        wake = 0;
    }

    long remaining(long start, long now, long retired) {
        if (mips == 0 || retired <= 0)
            return 0;
        if (next == 0 || start - next > 15000000L)
            next = start;
        next += retired * 1000L / mips;
        return Math.max(0L, next - now);
    }

    /** The counter can start at a saved instruction number on resume. */
    static final class Meter {
        private long last = -1, steps;
        private volatile long active;
        private volatile int rate = -1;

        boolean due(long ms) {
            return last < 0 || ms - last >= 1000;
        }

        void sample(long ms, long count) {
            if (last >= 0 && ms > last && count >= steps) {
                active += ms - last;
                rate = (int) Math.round((count - steps) / (1000.0 * (ms - last)));
            }
            last = ms;
            steps = count;
        }

        void pause() {
            last = -1;
        }

        long seconds() {
            return active / 1000;
        }

        int mips() {
            return rate;
        }
    }
}
