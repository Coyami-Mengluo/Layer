package dev.layer.vm;

import android.content.Context;
import android.graphics.*;
import android.view.View;

/** The same three panes form both the wordmark and the illustration on a VM. */
final class Prism extends View {
    private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path tile = new Path(), side = new Path(), glint = new Path();
    private final boolean mark;
    private final int family;
    private static final int ALPINE = 10, ANDROID = 11, INSTALLER = 12;

    static int familyOf(Guest g) {
        if (g.androidX86)
            return ANDROID;
        if (g.debianInstaller)
            return INSTALLER;
        if (g.alpine)
            return ALPINE;
        return g.kind;
    }

    static String symbol(Guest g) {
        if (g.lab())
            return "stack";
        switch (familyOf(g)) {
            case ANDROID:
                return "handset";
            case ALPINE:
                return "mountain";
            case INSTALLER:
                return "download";
            case Guest.LINUX:
                return "terminal";
            case Guest.FLOPPY:
                return "screen";
            default:
                return "disk";
        }
    }

    static int[] tint(Guest g) {
        if (g.lab())
            return new int[] {0xff68deff, 0xff635afa};
        switch (familyOf(g)) {
            case ANDROID:
                return new int[] {0xff70d9bc, 0xff10877f};
            case ALPINE:
                return new int[] {0xff7bcdfa, 0xff346ab4};
            case INSTALLER:
                return new int[] {0xffef97b4, 0xffa04c7c};
            case Guest.LINUX:
                return new int[] {0xfff6b783, 0xffce626f};
            case Guest.FLOPPY:
                return new int[] {0xff89a2ff, 0xff4943b6};
            default:
                return new int[] {0xff67e2eb, 0xff157cad};
        }
    }

    private final Shader[] faces = new Shader[3], sides = new Shader[3];
    private final Shader halo, base, lip, streak;

    Prism(Context context, int family, boolean mark) {
        super(context);
        this.mark = mark;
        this.family = family;
        tile.moveTo(-92, -4);
        tile.lineTo(-12, -43);
        tile.quadTo(0, -49, 12, -43);
        tile.lineTo(92, -4);
        tile.quadTo(101, 1, 92, 6);
        tile.lineTo(12, 45);
        tile.quadTo(0, 51, -12, 45);
        tile.lineTo(-92, 6);
        tile.quadTo(-101, 1, -92, -4);
        tile.close();
        side.moveTo(-96.5f, 1);
        side.lineTo(-96.5f, 9);
        side.quadTo(-96.5f, 12, -92, 14);
        side.lineTo(-12, 53);
        side.quadTo(0, 59, 12, 53);
        side.lineTo(92, 14);
        side.quadTo(96.5f, 12, 96.5f, 9);
        side.lineTo(96.5f, 1);
        side.lineTo(0, 45);
        side.close();
        int[][] colors;
        switch (family) {
            case ANDROID:
                colors = new int[][] {{0xe3529fcd, 0xc0396194, 0xff85badd},
                        {0xef6adac4, 0xbd16877a, 0xffa6f2dc}, {0xffccf6ee, 0xe345b6a6, 0xff86d6b8}};
                break;
            case ALPINE:
                colors = new int[][] {{0xe57d93e2, 0xc0424b97, 0xff879ee3},
                        {0xef79c6f8, 0xc34578bd, 0xff98c2ed}, {0xffdaf4ff, 0xdd63b1e1, 0xff9edaf4}};
                break;
            case INSTALLER:
                colors = new int[][] {{0xe58f70bd, 0xc0433b84, 0xffa390cf},
                        {0xefda87bc, 0xbd954777, 0xffefbdd3}, {0xffffdce7, 0xe3d57c98, 0xfff2a8ad}};
                break;
            case Guest.LINUX:
                colors = new int[][] {{0xe59c81c7, 0xc05c498f, 0xffb7a2de},
                        {0xefda8f99, 0xbdba5367, 0xffe9a1ad}, {0xffffecd6, 0xe4eb996c, 0xffe98a94}};
                break;
            case Guest.HARD:
            case Guest.CD:
                colors = new int[][] {{0xe7535bff, 0xbb243ccf, 0xff529aff},
                        {0xe75bf5dc, 0xbb009eb5, 0xff23f4ee}, {0xffecfff9, 0xe373f8de, 0xff53b9e6}};
                break;
            default:
                colors = new int[][] {{0xe49b9bce, 0xc4434290, 0xff9590c1},
                        {0xea71bddb, 0xc33e65ac, 0xff7796cf}, {0xffd4f3fa, 0xd875b8de, 0xff98acd4}};
        }
        for (int i = 0; i < 3; i++) {
            faces[i] = new LinearGradient(
                    -70, -33, 42, 48, colors[i], new float[] {0, .59f, 1}, Shader.TileMode.CLAMP);
            sides[i] = new LinearGradient(-97, 0, 97, 0,
                    new int[] {0xfffaffff, colors[i][1], colors[i][0], 0xfff9ffff, colors[i][2],
                            colors[i][1], 0xffd5ffff},
                    new float[] {0, .05f, .43f, .5f, .53f, .90f, 1}, Shader.TileMode.CLAMP);
        }
        halo = new RadialGradient(
                0, 0, 115, new int[] {0x3f72beef, 0x200d7dda, 0x004784ff}, null, Shader.TileMode.CLAMP);
        base = new RadialGradient(
                0, 0, 100, new int[] {0x9c141451, 0x561a1562, 0x002544ae}, null, Shader.TileMode.CLAMP);
        lip = new LinearGradient(-90, -24, 90, 42,
                new int[] {0xffffffff, 0x88deefff, 0xfff3ffff, 0x6f99dfff, 0xfaffffff}, null,
                Shader.TileMode.CLAMP);
        streak = new LinearGradient(-67, -10, 35, 31,
                new int[] {0x00ffffff, 0x9effffff, 0x00ffffff, 0x33ffffff}, null, Shader.TileMode.CLAMP);
    }

    private void fill(Canvas c, Path shape, Shader s) {
        p.setStyle(Paint.Style.FILL);
        p.setShader(s);
        p.setAlpha(255);
        c.drawPath(shape, p);
    }

    private void edge(Canvas c, Path shape, float w, int opacity) {
        p.setShader(lip);
        p.setStyle(Paint.Style.STROKE);
        p.setStrokeWidth(w);
        p.setAlpha(opacity);
        p.setStrokeJoin(Paint.Join.ROUND);
        c.drawPath(shape, p);
    }

    private void aura(Canvas c, float height, float x, float y, Shader shade) {
        c.save();
        c.translate(0, height);
        c.scale(x, y);
        p.setStyle(Paint.Style.FILL);
        p.setShader(shade);
        p.setAlpha(255);
        c.drawCircle(0, 0, 115, p);
        c.restore();
    }

    @Override
    protected void onDraw(Canvas c) {
        float scale = Math.min(getWidth() / (mark ? 204f : 268f), getHeight() / (mark ? 190f : 202f));
        c.save();
        c.translate(getWidth() / 2f, getHeight() / 2f);
        c.scale(scale, scale);
        if (!mark) {
            aura(c, 0, 1.3f, .83f, halo);
            aura(c, 74, 1, .185f, base);
        }
        for (int i = 0; i < 3; i++) {
            c.save();
            c.translate(0, (1 - i) * (mark ? 36 : 32) - 5);
            if (mark) {
                p.setStyle(Paint.Style.FILL);
                p.setColor(new int[] {0xffad9aff, 0xff81baff, 0xffcaffff}[i]);
                p.setShader(null);
                c.drawPath(tile, p);
                edge(c, tile, 4, 195);
            } else {
                fill(c, side, sides[i]);
                edge(c, side, 1.15f, 150);
                fill(c, tile, faces[i]);
                c.save();
                c.clipPath(tile);
                p.setShader(streak);
                c.drawRect(-103, -50, 103, 50, p);
                glint.reset();
                glint.moveTo(-96, -2);
                glint.lineTo(-35, -48);
                glint.lineTo(50, -48);
                glint.cubicTo(44, -22, -22, 18, -96, -2);
                p.setShader(null);
                p.setColor(0x50ffffff);
                c.drawPath(glint, p);
                c.restore();
                edge(c, tile, 1.35f, 247);
                c.save();
                c.scale(.945f, .898f);
                edge(c, tile, .8f, 152);
                c.restore();
            }
            c.restore();
        }
        if (!mark) {
            c.translate(0, -36);
            c.scale(1, .535f);
            c.rotate(-26);
            p.setShader(null);
            p.setColor(0xeeffffff);
            p.setStyle(Paint.Style.STROKE);
            p.setStrokeCap(Paint.Cap.ROUND);
            p.setStrokeJoin(Paint.Join.ROUND);
            p.setStrokeWidth(5);
            if (family == ANDROID) {
                c.drawRoundRect(-16, -27, 16, 27, 7, 7, p);
                c.drawLine(-5, 19, 5, 19, p);
            } else if (family == ALPINE) {
                glint.reset();
                glint.moveTo(-34, 18);
                glint.lineTo(-10, -21);
                glint.lineTo(15, 18);
                glint.close();
                glint.moveTo(4, 1);
                glint.lineTo(15, -13);
                glint.lineTo(35, 18);
                glint.lineTo(15, 18);
                c.drawPath(glint, p);
            } else if (family == INSTALLER) {
                c.drawLine(0, -25, 0, 8, p);
                c.drawLine(-14, -4, 0, 10, p);
                c.drawLine(14, -4, 0, 10, p);
                c.drawLine(-24, 23, 24, 23, p);
            } else if (family == Guest.LINUX) {
                glint.reset();
                glint.moveTo(-24, -16);
                glint.lineTo(-7, 1);
                glint.lineTo(-24, 18);
                c.drawPath(glint, p);
                c.drawLine(-2, 18, 23, 18, p);
            } else if (family == Guest.CD || family == Guest.HARD) {
                c.drawCircle(0, 0, 23, p);
                c.drawCircle(0, 0, 4, p);
            } else {
                c.drawRoundRect(-30, -22, 30, 16, 7, 7, p);
                c.drawLine(0, 16, 0, 25, p);
                c.drawLine(-12, 25, 12, 25, p);
            }
        }
        c.restore();
    }
}
