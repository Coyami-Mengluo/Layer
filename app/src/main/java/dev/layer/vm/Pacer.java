package dev.layer.vm;

/** Instruction cap, accounted in the same units as Core.count(). No catch-up after a pause. */
final class Pacer {
    private final int mips;
    private long next;

    Pacer(int limit) {
        mips = Math.max(0, Math.min(1000, limit));
    }

    int batch(boolean serial) {
        int normal = serial ? 180000 : 45000;
        return mips == 0 ? normal : Math.min(mips * 6000, normal);
    }

    void reset() {
        next = 0;
    }

    long remaining(long start, long now, long retired) {
        if (mips == 0 || retired <= 0)
            return 0;
        if (next == 0 || start - next > 15000000L)
            next = start;
        next += retired * 1000L / mips;
        return Math.max(0L, next - now);
    }
}
