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
        void paste();
        void pasteText(String text);
        void special(int key);
        void contact(int event);
    }
    final Send target;
    private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
    private final Paint bg = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final Bitmap raster = Bitmap.createBitmap(320, 200, Bitmap.Config.ARGB_8888);
    private Bitmap screen;
    private GpuScreen gpu;
    private final int[] pixels = new int[64000], table = new int[256];
    private final char[] line = new char[80];
    private final boolean compactLab;
    private final RectF targetBox = new RectF();
    private byte[] frame;
    private int mode;
    private float zoom = 1, dx = 0, dy = 0;
    private long lastPinch = -2000;
    private final ScaleGestureDetector pinch;
    private final GestureDetector pan;
    private final Touch touch;
    private final Runnable held;
    private final int slop;
    private volatile boolean touching;
    private boolean multi;
    private float focusX, focusY;
    private static final int[] palette = {0xff03060d, 0xff10288c, 0xff14a86e, 0xff159eaf, 0xffb23144,
            0xff9b329a, 0xffaf6a34, 0xffcbd4e8, 0xff63708b, 0xff829aff, 0xff79ffc5, 0xff75f8ff, 0xffff8393,
            0xfff69ffc, 0xffffdf89, 0xffffffff};
    private static final String EXT = "ÇüéâäàåçêëèïîìÄÅÉæÆôöòûùÿÖÜ¢£¥₧ƒáíóúñÑªº¿⌐¬½¼¡«»░▒▓│┤╡╢╖╕╣║╗╝╜╛┐"
            + "└┴┬├─┼╞╟╚╔╩╦╠═╬╧╨╤╥╙╘╒╓╫╪┘┌█▄▌▐▀αßΓπΣσµτΦΘΩδ∞φε∩≡±≥≤⌠⌡÷≈°∙·√ⁿ²■ ";

    ConsoleView(Context c, Send target, boolean compactLab) {
        super(c);
        this.compactLab = compactLab;
        this.target = target;
        touch = new Touch(target::contact);
        held = touch::hold;
        slop = ViewConfiguration.get(c).getScaledTouchSlop();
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
        pinch.setQuickScaleEnabled(false);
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
                dx = zoom == 1 ? 0 : getWidth() / 2f - e.getX();
                dy = zoom == 1 ? 0 : getHeight() / 2f - e.getY();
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
        if (mode != 3 || touch.device() == Touch.NONE) {
            pan.onTouchEvent(e);
            return true;
        }
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            multi = false;
            touching = touch.begin(e.getX(), e.getY());
            if (touching) {
                int tool = e.getToolType(0);
                boolean precise = tool == MotionEvent.TOOL_TYPE_STYLUS || tool == MotionEvent.TOOL_TYPE_MOUSE;
                boolean zooming = zoom > 1f || e.getEventTime() - lastPinch < 1500;
                // Deliver drag samples as they arrive. GuestInput coalesces
                // excess motion without discarding either end of the gesture.
                if (touch.device() == Touch.DIRECT && !zooming)
                    requestUnbufferedDispatch(e);
                long age = android.os.SystemClock.uptimeMillis() - e.getEventTime();
                long delay = touch.delay(precise, zooming, age);
                if (delay == 0 && (precise || !zooming))
                    touch.hold();
                else
                    postDelayed(held, delay);
            }
        } else if (action == MotionEvent.ACTION_POINTER_DOWN) {
            cancelContact();
            multi = true;
            lastPinch = e.getEventTime();
            focusX = (e.getX(0) + e.getX(1)) / 2;
            focusY = (e.getY(0) + e.getY(1)) / 2;
        } else if (action == MotionEvent.ACTION_MOVE && e.getPointerCount() == 2) {
            lastPinch = e.getEventTime();
            float x = (e.getX(0) + e.getX(1)) / 2;
            float y = (e.getY(0) + e.getY(1)) / 2;
            dx += x - focusX;
            dy += y - focusY;
            focusX = x;
            focusY = y;
            invalidate();
        } else if (action == MotionEvent.ACTION_MOVE && touching && !multi) {
            touch.move(e.getX(), e.getY(), slop);
        } else if (action == MotionEvent.ACTION_UP) {
            removeCallbacks(held);
            if (touching && !multi)
                touch.finish(e.getX(), e.getY());
            touching = false;
        } else if (action == MotionEvent.ACTION_CANCEL)
            cancelContact();
        return true;
    }

    // The VM thread reads only this hint, not the View or gesture state.
    // It becomes true before the pinch/long-press timer queues any input.
    boolean touchActive() {
        return touching;
    }

    void cancelContact() {
        touching = false;
        removeCallbacks(held);
        touch.cancel();
    }

    void pointer(int type) {
        cancelContact();
        touch.setDevice(type);
        setContentDescription(type == Touch.NONE ? "虚拟机屏幕，轻触显示键盘，双指缩放"
                        : touch.absolute()       ? "虚拟机屏幕，单指操作，双指缩放"
                                                 : "虚拟机触控板，轻点单击，长按拖动");
    }

    @Override
    protected void onDetachedFromWindow() {
        cancelContact();
        super.onDetachedFromWindow();
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        cancelContact();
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
                | EditorInfo.IME_ACTION_NONE | EditorInfo.IME_FLAG_FORCE_ASCII
                | EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING;
        return new BaseInputConnection(this, false) {
            @Override
            public boolean performContextMenuAction(int id) {
                if (id == android.R.id.paste || id == android.R.id.pasteAsPlainText) {
                    target.paste();
                    return true;
                }
                return super.performContextMenuAction(id);
            }

            @Override
            public boolean commitText(CharSequence s, int end) {
                // Some keyboards send a clipboard suggestion as one IME
                // commit. Validate the entire line before passing any keys.
                if (s.length() > 1)
                    target.pasteText(s.toString());
                else if (s.length() == 1)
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
        if (code == KeyEvent.KEYCODE_PASTE
                || (code == KeyEvent.KEYCODE_V && event.isCtrlPressed() && event.isShiftPressed())) {
            if (event.getRepeatCount() == 0)
                target.paste();
            return true;
        }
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

    private void changeMode(int to) {
        if (mode != to) {
            mode = to;
            if(to!=3 && gpu!=null){
                gpu=null;
                setBackgroundColor(0xff03060d);
            }
            zoom = 1;
            dx = dy = 0;
        }
    }

    void video(int[] data, int w, int h, int rows,GpuScreen surface) {
        if(gpu!=surface){
            gpu=surface;
            setBackgroundColor(gpu==null?0xff03060d:Color.TRANSPARENT);
        }
        if(gpu==null){
            if (screen == null)
                screen = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
            int top = rows >>> 16;
            screen.setPixels(data, top * w, w, 0, top, w, (rows & 65535) - top);
        }
        changeMode(3);
        invalidate();
    }

    void render(int mode, byte[] data) {
        if (this.mode == mode && Arrays.equals(frame, data))
            return;
        changeMode(mode);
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
        if (frame == null && mode != 3)
            return;
        boolean graphics = mode == 2 || mode == 3;
        Bitmap picture = mode == 3 ? screen : raster;
        int columns = mode == 1 ? (frame.length - 2) / (2 * Terminal.ROWS) : 80;
        int rows = Terminal.ROWS, visibleColumns = columns, pos = 2 * rows * columns;
        int cursor = graphics ? 65535 : (frame[pos] & 255) | ((frame[pos + 1] & 255) << 8);
        // The built-in Lab is a line-oriented demo. Fit the occupied area
        // without changing the serial grid, the saved state or guest output.
        if (compactLab && mode == 1) {
            visibleColumns = 44;
            rows = 12;
            for (int i = 0; i < columns * Terminal.ROWS; i++) {
                if (i == cursor || frame[i * 2] > 32 || (frame[i * 2 + 1] & 240) != 0) {
                    visibleColumns = Math.max(visibleColumns, i % columns + 1);
                    rows = Math.max(rows, i / columns + 1);
                }
            }
        }
        float w = gpu!=null?gpu.width:graphics ? picture.getWidth() : visibleColumns * 14;
        float h = gpu!=null?gpu.height:graphics ? picture.getHeight() : rows * 28;
        float s = zoom * Math.min(getWidth() / w, getHeight() / h);
        if (compactLab && mode == 1)
            s *= .92f;
        float mx = Math.max(0, (s * w - getWidth()) / 2), my = Math.max(0, (s * h - getHeight()) / 2);
        dx = Math.min(mx, Math.max(-mx, dx));
        dy = Math.min(my, Math.max(-my, dy));
        c.save();
        float left = (getWidth() - s * w) * .5f + dx;
        float top = (getHeight() - s * h) * .5f + dy;
        touch.bounds(left, top, s * w, s * h);
        c.translate(left, top);
        c.scale(s, s);
        if (gpu!=null) {
            gpu.viewport(left,top,s*w,s*h,getWidth(),getHeight());
        } else if (graphics) {
            targetBox.set(0, 0, w, h);
            c.drawBitmap(picture, null, targetBox, bg);
        } else {
            c.clipRect(0, 0, w, h);
            for (int y = 0; y < rows; y++) {
                int start = 0;
                while (start < columns) {
                    int index = (y * columns + start) * 2, style = frame[index + 1] & 255, end = start;
                    while (end < columns && (frame[2 * (y * columns + end) + 1] & 255) == style) {
                        int ch = frame[2 * (y * columns + end)] & 255;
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
            if (cursor < columns * rows) {
                int x = (cursor % columns) * 14, y = (cursor / columns) * 28;
                bg.setColor(0xffddf5ff);
                c.drawRect(x, y + 24, x + 14, y + 27, bg);
            }
        }
        c.restore();
    }
}
