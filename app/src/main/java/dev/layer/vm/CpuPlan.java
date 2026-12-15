package dev.layer.vm;

/** Map a host CPU and memory budget to one stable cold-boot topology. */
final class CpuPlan {
    static final int MAX = 8;
    final int available;
    private final long hostMiB;
    private final boolean lowMemory;

    CpuPlan(int processors, long hostMiB, boolean lowMemory) {
        this.available = Math.max(1, processors);
        this.hostMiB = hostMiB;
        this.lowMemory = lowMemory;
    }

    // Leave a CPU for the UI, system and rendering where possible. The
    // translated CPUs synchronize on shared devices, so a bigger machine
    // does not automatically benefit from exposing all its CPUs.
    int recommend(BootOptions.Item item, int ramMiB) {
        if (item == null || !item.multiCore() || ramMiB < 256 || available < 3
                || lowMemory || hostMiB - ramMiB < 896)
            return 1;
        // Keep installed GNOME at two translated CPUs by default. The
        // manual topology selector is still available for CPU-heavy jobs.
        boolean desktop = item.liveDesktop() || item.harmony() || item.android();
        int target = desktop && ramMiB >= 1536 && hostMiB >= 5632 ? 4 : 2;
        return Math.min(target, Math.max(2, available / 2));
    }

    static boolean valid(int count) {
        return count >= 1 && count <= MAX;
    }
}
