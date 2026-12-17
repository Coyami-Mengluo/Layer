package dev.layer.vm;

/** Instruction cap, accounted in the same units as Core.count(). No catch-up after a pause. */
final class Pacer {
    // Front-end tuning is per guest. None of these choices changes the
    // number of online processors, the PIT frequency or the disk format.
    enum Desktop {
        BASE("原速", 0, 108, false),
        CLOCK("时钟", 4, 108, false),
        DIRECT("跟手", 4, 55, false),
        BOOST("加速", 8, 55, false),
        TURNS("交替", 8, 55, true),
        SERIAL("轮转", 0, 108, true),
        CONTROL("对照", 0, 108, true);

        static final Desktop DEFAULT = DIRECT;
        final String label;
        final int boost, moveMs;
        final boolean turns;
        Desktop(String label, int boost, int moveMs, boolean turns) {
            this.label = label;
            this.boost = boost;
            this.moveMs = moveMs;
            this.turns = turns;
        }
        static Desktop restore(String value) {
            for (Desktop d : values())
                if (d.name().equals(value)) return d;
            return DEFAULT;
        }
        // The installed desktop was measured on ARM64 with two translated
        // vCPUs. Don't silently serialize other guests or CPU configurations.
        static boolean canChoose(boolean installed3D, int cores, int maxMips, boolean jit, String abi) {
            return installed3D && cores == 2 && maxMips == 0 && jit && "arm64-v8a".equals(abi);
        }
        static Desktop schedule(String value) {
            return CLOCK.name().equals(value) ? CLOCK : SERIAL;
        }
        Desktop otherSchedule() {
            return this == SERIAL ? CLOCK : SERIAL;
        }
        Desktop next() {
            Desktop[] list = values();
            return list[(ordinal() + 1) % list.length];
        }
    }
    private static final long VIDEO_FRAME = 16_666_667L;
    private static final long INTERACTIVE = 1_600_000L, QUIET = 4_000_000L;
    private static final int MIN_BATCH = 1024;
    private final int mips, maxBatch;
    private long shortUntil;
    private int steadyBatch;
    private long next;
    private long wake;
    private long lastFrame, dueFrame, period, nextDamage;

    Pacer(int limit) {
        this(limit, false);
    }

    Pacer(int limit, boolean arm64) {
        mips = Math.max(0, Math.min(1000, limit));
        maxBatch = arm64 ? 4_000_000 : 480000;
    }

    int batch(boolean serial) {
        int normal = serial ? 180000 : 45000;
        return mips == 0 ? normal : Math.min(mips * 6000, normal);
    }

    void reset() {
        next = wake = lastFrame = dueFrame = period = shortUntil = nextDamage = 0;
        steadyBatch = 0;
    }

    // Avoid accumulating one batch of slippage on every presentation.
    // A late VM may drop a frame, but never queues stale frames to catch up.
    boolean frame(long now, boolean video, boolean sleeping, boolean last) {
        return frame(now,video,sleeping,last,false);
    }

    // The 60 Hz poll also checks for serial text and pointer mode changes.
    // An empty poll must not delay the first real frame after an idle period.
    boolean frame(long now, boolean video, boolean sleeping, boolean last, boolean dirty) {
        long step = video ? VIDEO_FRAME : 33_333_333L;
        boolean damage = video && dirty && (nextDamage == 0 || now >= nextDamage);
        if (!last && !damage && period == step && now < dueFrame
                && !(sleeping && now - lastFrame >= step * 3 / 4))
            return false;
        if (damage || period != step || now - dueFrame >= step || now < dueFrame - step / 4)
            dueFrame = now;
        // Bound retries when SurfaceTexture still owns the previous buffer.
        if (damage)
            nextDamage = now + INTERACTIVE;
        lastFrame = now;
        period = step;
        dueFrame += step;
        return true;
    }

    void presented(long now) {
        nextDamage = now + VIDEO_FRAME;
    }

    // Only extend steady, uncapped graphics runs. Keep short slices across
    // a burst of input (including a deferred tap release), and after a pause.
    int budget(int current, long now, boolean input) {
        if (input || period != VIDEO_FRAME)
            shortUntil = now + 4 * VIDEO_FRAME;
        if (steadyBatch == 0 || mips != 0 || current <= MIN_BATCH || now - shortUntil < 0)
            return current;
        long left = Math.min(VIDEO_FRAME, dueFrame - now);
        if (left <= INTERACTIVE)
            return current;
        // Divide the estimated work evenly, instead of leaving a tiny tail
        // that would take another full interactive slice before the frame check.
        long work = (steadyBatch * left + INTERACTIVE - 1) / INTERACTIVE;
        long cap = Math.min(maxBatch, steadyBatch * QUIET / INTERACTIVE);
        long slices = (work + cap - 1) / cap;
        return (int) Math.max(current, (work + slices - 1) / slices);
    }

    // Keep estimating the short batch even when we issued a longer one.
    // This lets the next input immediately cancel the extension.
    int adapt(int current, int issued, long elapsedNs, boolean video) {
        steadyBatch = 0;
        if (elapsedNs <= 0)
            return current;
        int high = mips == 0 ? maxBatch : Math.min(mips * 6000, maxBatch);
        long target = video ? INTERACTIVE : 3_200_000L;
        long estimate = issued * target / elapsedNs;
        if (estimate > current * 3L / 4 && estimate < current * 5L / 4) {
            if (video)
                steadyBatch = (int) estimate;
            return current;
        }
        long nextBatch = (3L * current + Math.min(4L * current, estimate)) / 4;
        if (elapsedNs > 4 * target)
            nextBatch = Math.max(current / 4, estimate);
        return (int) Math.max(MIN_BATCH, Math.min(high, nextBatch));
    }

    // PIT time spent asleep does not count against the CPU cap. Keep the
    // next wake-up anchored to the clock, not to the end of a GPU upload.
    long idle(long start, long now, long ticks, int scale) {
        next = 0;
        steadyBatch = 0;
        shortUntil = now + 4 * VIDEO_FRAME;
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

    // Lifecycle and menu changes wake a paused VM. Recheck the volatile
    // flags under the same monitor so a signal before wait() is not lost.
    static final class Gate {
        synchronized void await(java.util.function.BooleanSupplier suspended) throws InterruptedException {
            while (suspended.getAsBoolean())
                wait();
        }

        synchronized void signal() {
            notifyAll();
        }
    }

    // One writer per window (VM or GL thread). Keep the actual timestamps:
    // a burst followed by silence must age out even without a new frame.
    // The graphics poll is capped at 60 Hz, with room for forced refreshes.
    static final class Frames {
        private final long[] times = new long[128];
        private int next, size;

        synchronized void record(long ms) {
            times[next] = ms;
            next = (next + 1) % times.length;
            if (size < times.length)
                ++size;
        }

        synchronized int count(long now) {
            int total = 0;
            for (int i = 1; i <= size; ++i) {
                long age = now - times[(next + times.length - i) % times.length];
                if (age >= 1000)
                    break;
                if (age >= 0)
                    ++total;
            }
            return total;
        }

        synchronized void reset() {
            next = size = 0;
        }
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
