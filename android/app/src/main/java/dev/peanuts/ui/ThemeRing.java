package dev.peanuts.ui;

import android.graphics.Canvas;
import android.graphics.ColorFilter;
import android.graphics.LinearGradient;
import android.graphics.Outline;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.Shader;
import android.graphics.SweepGradient;
import android.graphics.drawable.Drawable;
import android.view.View;
import android.view.ViewOutlineProvider;

/**
 * The ring around a starting game's cover (StartView, the bottom screen and the game's own start page) in the chosen theme: the cover becomes round
 * and the ring is the theme's own (Aurora's light from green to violet, Contours' two map lines around it, Horizon's sunset, Paper's ink line).
 * Classic keeps its rounded square in banana yellow, as before.
 */
final class ThemeRing {
    private ThemeRing() {}

    /** StartView: the ring view and the cover's tile, laid out around each other */
    static void apply(View ring, View tile) {
        String k = Themes.current(ring.getContext());
        if (Themes.CLASSIC.equals(k)) return;
        float d = ring.getResources().getDisplayMetrics().density;
        ring.setBackground(new Ring(k, d, ring.getContext().getColor(dev.nxnative.android.R.color.bn_accent)));
        tile.setOutlineProvider(new ViewOutlineProvider() {
            @Override public void getOutline(View v, Outline o) { o.setOval(0, 0, v.getWidth(), v.getHeight()); }
        });
        tile.setClipToOutline(true);
    }

    private static final class Ring extends Drawable {
        private final String key;
        private final float d;
        private final int accent;
        private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        private int alpha = 255;

        Ring(String key, float d, int accent) {
            this.key = key;
            this.d = d;
            this.accent = accent;
            p.setStyle(Paint.Style.STROKE);
        }

        @Override public void draw(Canvas c) {
            Rect b = getBounds();
            float cx = b.exactCenterX(), cy = b.exactCenterY(), r = Math.min(b.width(), b.height()) / 2f;
            p.setShader(null);
            p.setAlpha(alpha);
            switch (key) {
                case Themes.AURORA:
                    p.setShader(new SweepGradient(cx, cy, new int[] {0xFF74E0AE, 0xFF19B5C2, 0xFFB9A4FF, 0xFF74E0AE}, null));
                    stroke(c, cx, cy, r, 3.5f);
                    break;
                case Themes.HORIZON:
                    p.setShader(new LinearGradient(0, cy - r, 0, cy + r, new int[] {0xFFFFE0AE, 0xFFFFB36B, 0xFF6A2E5C}, new float[] {0, 0.5f, 1}, Shader.TileMode.CLAMP));
                    stroke(c, cx, cy, r, 3.5f);
                    break;
                case Themes.CONTOURS:
                    p.setColor(0xFFFF9F5A);
                    p.setAlpha(alpha);
                    stroke(c, cx, cy, r, 3);
                    p.setAlpha(alpha / 2);
                    stroke(c, cx, cy, r + 8 * d, 1.2f);
                    p.setAlpha(alpha / 4);
                    stroke(c, cx, cy, r + 15 * d, 1);
                    break;
                case Themes.PAPER:
                    p.setColor(0xFF1E2226);
                    p.setAlpha(alpha * 46 / 255);
                    c.save();
                    c.translate(3 * d, 3 * d);
                    stroke(c, cx, cy, r, 2.5f);
                    c.restore();
                    p.setColor(0xFF2D5BA8);
                    p.setAlpha(alpha);
                    stroke(c, cx, cy, r, 2.5f);
                    break;
                case Themes.MONO:   // white, thin, and a grey one outside it
                    p.setColor(0xFFF2F2F2);
                    p.setAlpha(alpha);
                    stroke(c, cx, cy, r, 2);
                    p.setColor(0xFF6A6A6A);
                    p.setAlpha(alpha);
                    stroke(c, cx, cy, r + 6 * d, 1);
                    break;
                case Themes.FROST:   // ice: white at the top into ice blue
                    p.setShader(new LinearGradient(0, cy - r, 0, cy + r, 0xFFFFFFFF, 0xFF2C6CAA, Shader.TileMode.CLAMP));
                    stroke(c, cx, cy, r, 3.5f);
                    break;
                case Themes.IRIDESCENT:   // the sheen's colours around it
                    p.setShader(new SweepGradient(cx, cy, new int[] {0xFFF0A8E8, 0xFFB9A4FF, 0xFF8FE3E0, 0xFFC6F0A8, 0xFFF0A8E8}, null));
                    stroke(c, cx, cy, r, 3.5f);
                    break;
                case Themes.WINTER:   // a wreath, with a bow at the bottom
                    Winter.ring(c, p, cx, cy, r, d, alpha);
                    break;
                case Themes.CUSTOM:   // the player's accent
                    p.setColor(accent);
                    p.setAlpha(alpha);
                    stroke(c, cx, cy, r, 3);
                    break;
                default:   // Black and Game art
                    p.setColor(0xFFFFD43B);
                    p.setAlpha(alpha);
                    stroke(c, cx, cy, r, 2);
                    break;
            }
        }

        private void stroke(Canvas c, float cx, float cy, float r, float widthDp) {
            p.setStrokeWidth(widthDp * d);
            c.drawCircle(cx, cy, r - widthDp * d / 2, p);
        }

        @Override public void setAlpha(int a) { alpha = a; invalidateSelf(); }
        @Override public void setColorFilter(ColorFilter f) { p.setColorFilter(f); }
        @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
    }
}
