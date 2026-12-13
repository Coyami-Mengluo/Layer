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
        int[][] colors = family == Guest.LINUX
                ? new int[][] {{0xe7754eff, 0xba6128d6, 0xefaa73ff}, {0xefdc619a, 0xbde02a69, 0xfffd889b},
                          {0xffffefcb, 0xe3fca376, 0xfff6759e}}
                : family == Guest.HARD || family == Guest.CD
                ? new int[][] {{0xe7535bff, 0xbb243ccf, 0xff529aff}, {0xe75bf5dc, 0xbb009eb5, 0xff23f4ee},
                          {0xffecfff9, 0xe373f8de, 0xff53b9e6}}
                : new int[][] {{0xe49b9bce, 0xc4434290, 0xff9590c1}, {0xea71bddb, 0xc33e65ac, 0xff7796cf},
                          {0xffd4f3fa, 0xd875b8de, 0xff98acd4}};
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
            if (family == Guest.LINUX) {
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
