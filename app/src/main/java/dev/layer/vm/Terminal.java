package dev.layer.vm;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.Arrays;

/** A bounded VT-style text console for the guest's first serial port. */
final class Terminal {
    static final int DEFAULT_COLS = 80, ROWS = 25;
    final int columns, screen;
    final byte[] cells;
    private int x, y, saveX, saveY, style = 7, state, len;
    private final char[] command = new char[72];
    private static final int[] colors = {0, 4, 2, 6, 1, 5, 3, 7};
    private boolean bold;
    boolean visible = true, requestedCursor = false;

    Terminal() {
        this(DEFAULT_COLS);
    }

    static boolean validColumns(int n) {
        return n == 40 || n == 60 || n == DEFAULT_COLS;
    }

    Terminal(int columns) {
        if (!validColumns(columns))
            throw new IllegalArgumentException("串口列数无效");
        this.columns = columns;
        screen = columns * ROWS;
        cells = new byte[screen * 2 + 2];
        erase(0, screen);
    }

    private void erase(int start, int end) {
        for (int i = Math.max(0, start); i < Math.min(screen, end); i++) {
            cells[2 * i] = 32;
            cells[2 * i + 1] = (byte) style;
        }
    }

    private void advance() {
        if (y < ROWS - 1) {
            y++;
            return;
        }
        System.arraycopy(cells, columns * 2, cells, 0, (screen - columns) * 2);
        erase(screen - columns, screen);
    }

    private int param(int index, int fallback) {
        int value = 0, num = 0;
        for (int i = 0; i < len; i++) {
            if (command[i] == ';') {
                if (num == index)
                    break;
                num++;
            } else if (num == index && command[i] >= '0' && command[i] <= '9')
                value = Math.min(value * 10 + command[i] - '0', 9999);
        }
        return value == 0 ? fallback : value;
    }

    private void csi(int letter) {
        int n = param(0, 1), k = param(0, 0), cursor = y * columns + Math.min(columns - 1, x);
        switch (letter) {
            case 'A':
                y -= n;
                break;
            case 'B':
                y += n;
                break;
            case 'C':
                x += n;
                break;
            case 'D':
                x -= n;
                break;
            case 'E':
                x = 0;
                y += n;
                break;
            case 'F':
                x = 0;
                y -= n;
                break;
            case 'd':
                y = n - 1;
                break;
            case 'G':
                x = n - 1;
                break;
            case 'H':
            case 'f':
                x = param(1, 1) - 1;
                y = n - 1;
                break;
            case 'J':
                erase(k == 0 ? cursor : 0, k == 1 ? cursor + 1 : screen);
                break;
            case 'K':
                erase(k == 0 ? cursor : y * columns, k == 1 ? cursor + 1 : (y + 1) * columns);
                break;
            case 'X':
                erase(cursor, Math.min(cursor + n, (y + 1) * columns));
                break;
            case 'P': {
                int off = Math.min(n, (y + 1) * columns - cursor);
                System.arraycopy(cells, 2 * (cursor + off), cells, 2 * cursor,
                        2 * ((y + 1) * columns - cursor - off));
                erase((y + 1) * columns - off, (y + 1) * columns);
                break;
            }
            case 'h':
            case 'l':
                if (k == 25)
                    visible = letter == 'h';
                break;
            case 's':
                saveX = x;
                saveY = y;
                break;
            case 'u':
                x = saveX;
                y = saveY;
                break;
            case 'n':
                if (k == 6)
                    requestedCursor = true;
                break;
            case 'm':
                int count = 1;
                for (int i = 0; i < len; i++)
                    if (command[i] == ';')
                        count++;
                for (int i = 0; i < count; i++) {
                    int a = param(i, 0);
                    if (a == 0) {
                        bold = false;
                        style = 7;
                    } else if (a == 1) {
                        bold = true;
                        style |= 8;
                    } else if (a == 22) {
                        bold = false;
                        style &= ~8;
                    } else if (a == 7)
                        style = ((style & 15) << 4) | (style >> 4);
                    else if (a >= 30 && a < 38)
                        style = (style & 240) | colors[a - 30] | (bold ? 8 : 0);
                    else if (a >= 40 && a < 48)
                        style = (style & 15) | (colors[a - 40] << 4);
                    else if (a >= 90 && a < 98)
                        style = (style & 240) | colors[a - 90] | 8;
                    else if (a == 39)
                        style = (style & 240) | 7;
                    else if (a == 49)
                        style &= 15;
                }
        }
        x = Math.min(columns - 1, Math.max(0, x));
        y = Math.min(ROWS - 1, Math.max(0, y));
    }

    void receive(byte[] input) {
        for (byte b : input) {
            int v = b & 255;
            if (state == 3) {
                if (v == 7)
                    state = 0;
                else if (v == 27)
                    state = 1;
                continue;
            }
            if (v == 27) {
                state = 1;
                continue;
            }
            if (state == 1) {
                if (v == '7') {
                    saveX = x;
                    saveY = y;
                }
                if (v == '8') {
                    x = saveX;
                    y = saveY;
                }
                state = v == '[' ? 2 : v == ']' ? 3 : 0;
                len = 0;
                continue;
            }
            if (state == 2) {
                if (v >= 64 && v <= 126) {
                    csi(v);
                    state = 0;
                } else if (len < command.length)
                    command[len++] = (char) v;
                else
                    state = 0;
                continue;
            }
            if (v == 13)
                x = 0;
            else if (v == 10)
                advance();
            else if (v == 8)
                x = Math.max(0, x - 1);
            else if (v == 9)
                x = Math.min(columns - 1, (x + 8) & ~7);
            else if (v >= 32 && v != 127) {
                if (x >= columns) {
                    x = 0;
                    advance();
                }
                int i = 2 * (columns * y + x++);
                cells[i] = v < 128 ? b : (byte) '?';
                cells[i + 1] = (byte) style;
            }
        }
        int pos = visible ? y * columns + Math.min(columns - 1, x) : 65535;
        cells[screen * 2] = (byte) pos;
        cells[screen * 2 + 1] = (byte) (pos >> 8);
    }

    String queryReply() {
        requestedCursor = false;
        return "\033[" + (y + 1) + ";" + (Math.min(columns - 1, x) + 1) + "R";
    }

    byte[] copy() {
        return Arrays.copyOf(cells, cells.length);
    }

    // Save parser state too. A checkpoint can interrupt an ANSI escape sequence.
    static final int SCREEN_REQUESTED = 1, SCREEN_SEEN = 2;

    private int recordSize() {
        return cells.length + 2 * command.length + 8;
    }

    byte[] freeze(boolean screen, boolean seen) {
        ByteBuffer b = ByteBuffer.allocate(recordSize());
        b.put(cells);
        for (char ch : command)
            b.putChar(ch);
        int bits = (screen ? SCREEN_REQUESTED : 0) | (seen ? SCREEN_SEEN : 0) | (bold ? 4 : 0)
                | (visible ? 8 : 0) | (requestedCursor ? 16 : 0);
        b.put((byte) x).put((byte) y).put((byte) saveX).put((byte) saveY);
        b.put((byte) style).put((byte) state).put((byte) len).put((byte) bits);
        return b.array();
    }

    int restore(byte[] record) throws IOException {
        if (record == null || record.length != recordSize())
            throw new IOException("无法恢复终端");
        ByteBuffer b = ByteBuffer.wrap(record);
        b.get(cells);
        for (int i = 0; i < command.length; ++i)
            command[i] = b.getChar();
        x = b.get() & 255;
        y = b.get() & 255;
        saveX = b.get() & 255;
        saveY = b.get() & 255;
        style = b.get() & 255;
        state = b.get() & 255;
        len = b.get() & 255;
        int bits = b.get() & 255;
        if (x > columns || y >= ROWS || saveX > columns || saveY >= ROWS || state > 3
                || len > command.length || bits > 31)
            throw new IOException("终端休眠记录损坏");
        bold = (bits & 4) != 0;
        visible = (bits & 8) != 0;
        requestedCursor = (bits & 16) != 0;
        return bits & (SCREEN_REQUESTED | SCREEN_SEEN);
    }
}
