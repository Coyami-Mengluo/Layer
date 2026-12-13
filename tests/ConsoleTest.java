package dev.layer.vm;

import java.nio.charset.StandardCharsets;
import java.util.Random;

public final class ConsoleTest {
    private static void require(boolean value, String message) {
        if (!value)
            throw new AssertionError(message);
    }

    private static void send(Terminal terminal, String s) {
        terminal.receive(s.getBytes(StandardCharsets.US_ASCII));
    }

    private static int cell(Terminal t, int x, int y) {
        return t.cells[(x + y * t.columns) * 2] & 255;
    }

    public static void main(String[] args) throws java.io.IOException {
        for (int cols : new int[] {40, 60, 80}) {
            Terminal narrow = new Terminal(cols), copy = new Terminal(cols);
            send(narrow, "X".repeat(cols) + "Y");
            require(cell(narrow, cols - 1, 0) == 'X' && cell(narrow, 0, 1) == 'Y',
                    "wrap at configured width");
            send(narrow, "\033[999;999H\033[6n");
            require(narrow.queryReply().equals("\033[25;" + cols + "R"), "cursor respects grid");
            copy.restore(narrow.freeze(false, false));
            send(copy, "Z\n");
            require(cell(copy, cols - 1, 23) == 'Z', "scroll restored custom width");
            try {
                new Terminal(cols == 80 ? 40 : 80).restore(narrow.freeze(false, false));
                throw new AssertionError("incompatible terminal width");
            } catch (java.io.IOException expected) {
            }
        }
        Terminal before = new Terminal(), after = new Terminal();
        send(before, "Layer\0337\033[1;3");
        byte[] state = before.freeze(false, true);
        require(after.restore(state) == Terminal.SCREEN_SEEN, "saved console choice");
        send(before, "2mOK\0338A");
        send(after, "2mOK\0338A");
        require(java.util.Arrays.equals(after.copy(), before.copy()), "resume a partial escape command");
        state[state.length - 2] = (byte) 255;
        try {
            after.restore(state);
            throw new AssertionError("bad control sequence length");
        } catch (java.io.IOException expected) {
        }
        java.util.ArrayList<Integer> events = new java.util.ArrayList<>();
        Touch touch = new Touch(events::add);
        touch.bounds(100, 50, 960, 600);
        touch.setDevice(Touch.TABLET);
        require(!touch.begin(30, 90) && !touch.begin(1060, 140), "ignore letterbox taps");
        require(touch.begin(580, 350), "middle of display");
        touch.finish(580, 350);
        int center = Integer.MIN_VALUE | (1024 << 11) | 1024;
        require(events.equals(java.util.List.of(center | Touch.CONTACT, center)), "tap down and up");
        events.clear();
        touch.setDevice(Touch.DIRECT);
        require(touch.absolute() && touch.begin(580, 350), "direct touchscreen selection");
        touch.finish(580, 350);
        require(events.equals(java.util.List.of(center | Touch.CONTACT, center)), "direct touch at center");
        events.clear();
        touch.begin(155, 70);
        touch.move(156, 72, 10);
        touch.cancel();
        require(events.isEmpty(), "early pinch must not click");
        touch.bounds(-100, -200, 1200, 800);
        touch.begin(500, 200);
        touch.move(1100, 600, 4);
        touch.cancel();
        int corner = Integer.MIN_VALUE | (2047 << 11) | 2047;
        require(events.equals(java.util.List.of(center | Touch.CONTACT, corner | Touch.CONTACT, corner)),
                "zoomed drag and release on cancellation");
        events.clear();
        touch.setDevice(Touch.MOUSE);
        touch.begin(500, 200);
        touch.move(530, 204, 1);
        touch.finish(530, 204);
        require(events.equals(java.util.List.of(Integer.MIN_VALUE | Touch.RELATIVE | (1027 << 11) | 1044)),
                "touchpad relative motion");
        events.clear();
        touch.begin(20, 10);
        touch.hold();
        touch.setDevice(Touch.NONE);
        require(events.equals(java.util.List.of(
                        center | Touch.RELATIVE | Touch.CONTACT, center | Touch.RELATIVE)),
                "release while switching consoles");
        Terminal t = new Terminal();
        send(t, "abc\r\n12\033[31mR\033[0m\033[6n");
        require(t.requestedCursor && t.queryReply().equals("\033[2;4R"), "cursor report");
        require(cell(t, 2, 1) == 'R' && t.cells[165] == 4, "color sequence");
        send(t, "\0337\033[22;17Hx\0338z");
        require(cell(t, 3, 1) == 'z' && cell(t, 16, 21) == 'x', "restore cursor");
        send(t, "\033[2J\033[Habc\033[");
        send(t, "2D\033[P");
        require(cell(t, 1, 0) == 'c' && cell(t, 16, 21) == ' ', "split CSI and deletion");
        send(t, "\033[?25l");
        require(t.cells[4000] == -1 && t.cells[4001] == -1, "hidden cursor");
        send(t, "\033[?25h\033[25;1Hline\r\nnext");
        require(cell(t, 0, 23) == 'l' && cell(t, 0, 24) == 'n', "scroll");
        Random random = new Random(214);
        for (int i = 0; i < 3000; i++) {
            byte[] bytes = new byte[i % 243];
            random.nextBytes(bytes);
            t.receive(bytes);
            send(t, "\033[99999;99999H\033[429P\033[?25h");
            int pos = (t.cells[4000] & 255) | ((t.cells[4001] & 255) << 8);
            require(pos < t.screen || pos == 65535, "cursor outside terminal");
        }
        Pacer cap = new Pacer(2);
        require(cap.batch(true) == 12000, "batch size");
        require(cap.remaining(100000000L, 100100000L, 12000) == 5900000L, "instruction pacing");
        cap.reset();
        require(cap.remaining(400000000L, 409000000L, 12000) == 0, "slow host");
        require(new Pacer(0).remaining(1, 2, 60000) == 0, "unlimited mode");
        System.out.println("Terminal and instruction pacing OK");
    }
}
