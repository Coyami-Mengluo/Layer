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
        return t.cells[(x + y * Terminal.COLS) * 2] & 255;
    }

    public static void main(String[] args) {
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
            require(pos < Terminal.SCREEN || pos == 65535, "cursor outside terminal");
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
