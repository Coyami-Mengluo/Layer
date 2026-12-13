package dev.layer.vm;

import android.content.Context;
import android.graphics.*;
import android.text.InputType;
import android.view.*;
import android.view.inputmethod.*;
import java.util.Arrays;

final class ConsoleView extends View {
    interface Send {
        void type(String s);
        void special(int key);
    }
    final Send target;
    private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
    private final Paint bg = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final Bitmap raster = Bitmap.createBitmap(320, 200, Bitmap.Config.ARGB_8888);
    private final int[] pixels = new int[64000], table = new int[256];
    private final char[] line = new char[80];
    private final RectF targetBox = new RectF();
    private byte[] frame;
    private int mode;
    private float zoom = 1, dx = 0, dy = 0;
    private final ScaleGestureDetector pinch;
    private final GestureDetector pan;
    private static final int[] palette = {0xff03060d, 0xff10288c, 0xff14a86e, 0xff159eaf, 0xffb23144,
            0xff9b329a, 0xffaf6a34, 0xffcbd4e8, 0xff63708b, 0xff829aff, 0xff79ffc5, 0xff75f8ff, 0xffff8393,
            0xfff69ffc, 0xffffdf89, 0xffffffff};
    private static final String EXT = "ÇüéâäàåçêëèïîìÄÅÉæÆôöòûùÿÖÜ¢£¥₧ƒáíóúñÑªº¿⌐¬½¼¡«»░▒▓│┤╡╢╖╕╣║╗╝╜╛┐"
            + "└┴┬├─┼╞╟╚╔╩╦╠═╬╧╨╤╥╙╘╒╓╫╪┘┌█▄▌▐▀αßΓπΣσµτΦΘΩδ∞φε∩≡±≥≤⌠⌡÷≈°∙·√ⁿ²■ ";

    ConsoleView(Context c, Send target) {
        super(c);
        this.target = target;
        setBackgroundColor(0xff03060d);
        setFocusable(true);
        setFocusableInTouchMode(true);
        setContentDescription("虚拟机屏幕，轻触显示键盘，双指缩放");
        text.setTypeface(Typeface.MONOSPACE);
        text.setTextSize(24);
        text.setTextScaleX(14 / text.measureText("0"));
        pinch = new ScaleGestureDetector(c, new ScaleGestureDetector.SimpleOnScaleGestureListener() {
            @Override
            public boolean onScale(ScaleGestureDetector d) {
                float old = zoom;
                zoom = Math.max(1, Math.min(5, zoom * d.getScaleFactor()));
                dx = (dx - (d.getFocusX() - getWidth() / 2f)) * (zoom / old)
                        + (d.getFocusX() - getWidth() / 2f);
                dy = (dy - (d.getFocusY() - getHeight() / 2f)) * (zoom / old)
                        + (d.getFocusY() - getHeight() / 2f);
                invalidate();
                return true;
            }
        });
        pan = new GestureDetector(c, new GestureDetector.SimpleOnGestureListener() {
            @Override
            public boolean onDown(android.view.MotionEvent e) {
                return true;
            }
            @Override
            public boolean onScroll(
                    android.view.MotionEvent a, android.view.MotionEvent b, float x, float y) {
                if (!pinch.isInProgress()) {
                    dx -= x;
                    dy -= y;
                    invalidate();
                }
                return true;
            }
            @Override
            public boolean onSingleTapConfirmed(android.view.MotionEvent e) {
                return performClick();
            }
            @Override
            public boolean onDoubleTap(android.view.MotionEvent e) {
                zoom = zoom > 1 ? 1 : 2;
                dx = dy = 0;
                invalidate();
                return true;
            }
        });
    }

    @Override
    public boolean performClick() {
        super.performClick();
        keyboard();
        return true;
    }

    void keyboard() {
        requestFocus();
        getContext()
                .getSystemService(InputMethodManager.class)
                .showSoftInput(this, InputMethodManager.SHOW_IMPLICIT);
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        pinch.onTouchEvent(e);
        pan.onTouchEvent(e);
        return true;
    }

    @Override
    public boolean onCheckIsTextEditor() {
        return true;
    }

    @Override
    public InputConnection onCreateInputConnection(EditorInfo info) {
        info.inputType = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
                | InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD;
        info.imeOptions = EditorInfo.IME_FLAG_NO_FULLSCREEN | EditorInfo.IME_FLAG_NO_EXTRACT_UI
                | EditorInfo.IME_ACTION_NONE | EditorInfo.IME_FLAG_FORCE_ASCII;
        return new BaseInputConnection(this, false) {
            @Override
            public boolean commitText(CharSequence s, int end) {
                target.type(s.toString());
                return true;
            }
            @Override
            public boolean deleteSurroundingText(int before, int after) {
                for (int i = 0; i < Math.min(before, 64); i++)
                    target.type("\b");
                return true;
            }
            @Override
            public boolean performEditorAction(int code) {
                target.type("\r");
                return true;
            }
        };
    }

    @Override
    public boolean onKeyDown(int code, KeyEvent event) {
        if (code == KeyEvent.KEYCODE_BACK || code == KeyEvent.KEYCODE_VOLUME_DOWN
                || code == KeyEvent.KEYCODE_VOLUME_UP)
            return super.onKeyDown(code, event);
        int ch = event.getUnicodeChar();
        if (event.isCtrlPressed() && code >= KeyEvent.KEYCODE_A && code <= KeyEvent.KEYCODE_Z)
            target.type(String.valueOf((char) (1 + code - KeyEvent.KEYCODE_A)));
        else if (ch >= 32 && ch <= 126)
            target.type(String.valueOf((char) ch));
        else
            target.special(code);
        return true;
    }

    void render(int mode, byte[] data) {
        if (this.mode == mode && Arrays.equals(frame, data))
            return;
        this.mode = mode;
        frame = data;
        if (mode == 2) {
            for (int i = 0; i < 256; i++) {
                int j = 64000 + i * 4;
                table[i] = Color.rgb(data[j + 2] & 255, data[j + 1] & 255, data[j] & 255);
            }
            for (int i = 0; i < 64000; i++)
                pixels[i] = table[data[i] & 255];
            raster.setPixels(pixels, 0, 320, 0, 0, 320, 200);
        }
        invalidate();
    }

    @Override
    protected void onDraw(Canvas c) {
        if (frame == null)
            return;
        boolean graphics = mode == 2;
        float w = graphics ? 320 : 1120, h = graphics ? 200 : 700;
        float s = zoom * Math.min(getWidth() / w, getHeight() / h);
        float mx = Math.max(0, (s * w - getWidth()) / 2), my = Math.max(0, (s * h - getHeight()) / 2);
        dx = Math.min(mx, Math.max(-mx, dx));
        dy = Math.min(my, Math.max(-my, dy));
        c.save();
        c.translate((getWidth() - s * w) * .5f + dx, (getHeight() - s * h) * .5f + dy);
        c.scale(s, s);
        if (graphics) {
            targetBox.set(0, 0, 320, 200);
            c.drawBitmap(raster, null, targetBox, bg);
        } else {
            c.clipRect(0, 0, w, h);
            for (int y = 0; y < 25; y++) {
                int start = 0;
                while (start < 80) {
                    int index = (y * 80 + start) * 2, style = frame[index + 1] & 255, end = start;
                    while (end < 80 && (frame[2 * (y * 80 + end) + 1] & 255) == style) {
                        int ch = frame[2 * (y * 80 + end)] & 255;
                        line[end] = ch < 32 ? ' '
                                : ch < 127  ? (char) ch
                                : ch == 127 ? '⌂'
                                            : EXT.charAt(ch - 128);
                        end++;
                    }
                    if ((style >> 4) != 0) {
                        bg.setColor(palette[style >> 4]);
                        c.drawRect(start * 14, y * 28, end * 14, (y + 1) * 28, bg);
                    }
                    text.setColor(palette[style & 15]);
                    c.drawText(line, start, end - start, start * 14, y * 28 + 22, text);
                    start = end;
                }
            }
            int cursor = (frame[4000] & 255) | ((frame[4001] & 255) << 8);
            if (cursor < 2000) {
                int x = (cursor % 80) * 14, y = (cursor / 80) * 28;
                bg.setColor(0xffddf5ff);
                c.drawRect(x, y + 24, x + 14, y + 27, bg);
            }
        }
        c.restore();
    }
}
