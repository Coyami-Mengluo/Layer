package dev.layer.vm;

/** One UI producer, one VM consumer. Never wait for the VM in a touch callback. */
final class GuestInput {
    static final int EMPTY = -1; // No key or packed pointer report has this encoding.
    private final int[] events = new int[1024];
    private int first;
    private boolean pressed;
    private volatile int count;
    private boolean delivered, tap;
    private int pressIndex;
    private int lastContact;
    private long pressTicks, pressMs, lastTicks, progressMs;
    private static final long SECOND = 19_090_912L;

    // Slow desktop guests may see only a few virtual milliseconds in a
    // 55 ms host slice. Give an isolated tap a chance to span an input
    // cycle. Never extend a queue of keys, a second tap or a stalled VM.
    private boolean hold(long ticks, long ms, int index) {
        long elapsed = ticks - pressTicks;
        // A Linux touch report contains BTN_TOUCH, X, Y and SYN. Observe
        // the driver posting replacement buffers, not our used-ring write.
        // This hints at kernel progress, not at a composited desktop frame.
        int posted = (index - pressIndex) & 0xffff;
        if (ticks > lastTicks) {
            lastTicks = ticks;
            progressMs = ms;
        }
        // Xorg can still coalesce a press after kernel recycling. Never
        // shorten the guest's 25 ms window solely on the strength of an IRQ.
        if (pressIndex >= 0 && index >= 0 && posted >= 4 && posted <= 64 && elapsed >= SECOND / 40)
            return false;
        if (elapsed >= SECOND / 25)
            return false;
        if (ms - pressMs < 55)
            return true;
        // Host time is not virtual time: a 220 ms pulse could still be
        // shorter than one guest input cycle. Stop on new work or a stall.
        return count == 1 && ms - pressMs < 400 && ms - progressMs < 55
                && elapsed >= SECOND / 1000 && elapsed < SECOND / 40;
    }

    int remainingCapacity() {
        return events.length - count;
    }

    private static boolean absoluteDown(int event) {
        return event < 0 && (event & (Touch.RELATIVE | Touch.CONTACT)) == Touch.CONTACT;
    }

    synchronized boolean offer(int event) {
        int next = (first + count) % events.length;
        if (count == 0 && delivered && event == lastContact && absoluteDown(event))
            return true;
        // Keep the original contact and the latest position. An intervening
        // release, key or relative delta must retain its place in the stream.
        if (count >= 1 && absoluteDown(event)) {
            int last = (next + events.length - 1) % events.length;
            int before = (next + events.length - 2) % events.length;
            if (absoluteDown(events[last]) && (count == 1 ? delivered : absoluteDown(events[before]))) {
                events[last] = event;
                return true;
            }
        }
        boolean release = pressed && event < 0 && (event & Touch.CONTACT) == 0;
        if (count == events.length || (count >= events.length - 2 && !release))
            return false;
        if (event < 0)
            pressed = (event & Touch.CONTACT) != 0;
        events[next] = event;
        ++count;
        if (count == 1)
            notify();
        return true;
    }

    boolean pending() {
        return count != 0;
    }

    int poll() {
        return poll(-1, 0);
    }

    // A short tap can arrive as DOWN and UP in the same Android callback.
    // Send DOWN now and let the guest run before UP. Keep a host deadline
    // so a busy or halted guest cannot trap a release in the queue.
    int poll(long ticks, long ms) {
        return poll(ticks, ms, -1);
    }

    int poll(long ticks, long ms, int index) {
        return poll(ticks, ms, index, 55);
    }

    int poll(long ticks, long ms, int index, int moveMs) {
        if (count == 0)
            return EMPTY;
        synchronized (this) {
            int value = events[first];
            if (value < 0) {
                boolean down = absoluteDown(value);
                if (down) {
                    // Deliver the origin and the first drag position immediately.
                    // During a drag the host can outrun the virtual touchscreen.
                    // The kernel can recycle the report well before the desktop
                    // handles it. Keep only the latest position for one virtual
                    // refresh, bounded in host time even if guest time stalls.
                    // A following release, key or save always drains it now.
                    if (delivered && !tap && count == 1 && pressIndex >= 0 && index >= 0
                            && ticks >= pressTicks && ms >= pressMs) {
                        long age = ms - pressMs;
                        boolean recycling = ((index - pressIndex) & 0xffff) < 4;
                        // Once the driver has consumed the previous event,
                        // bound latency even on a very slow guest clock.
                        if ((age < 16 && recycling) || (age < (recycling ? 108 : moveMs)
                                && ticks - pressTicks < SECOND / 60))
                            return EMPTY;
                    }
                    lastContact = value;
                    tap = ticks >= 0 && !delivered;
                    pressIndex = index;
                    lastTicks = pressTicks = ticks;
                    progressMs = pressMs = ms;
                } else {
                    if (tap && ticks >= pressTicks && ms >= pressMs && (value & Touch.RELATIVE) == 0
                            && hold(ticks, ms, index))
                        return EMPTY;
                    tap = false;
                }
                delivered = down;
            }
            first = (first + 1) % events.length;
            --count;
            return value;
        }
    }

    // Only wake an idle VM. The explicit MIPS cap is paced separately.
    synchronized void idle(long ns) throws InterruptedException {
        if (count == 0 && ns > 0)
            wait(ns / 1_000_000L, (int) (ns % 1_000_000L));
    }
}
