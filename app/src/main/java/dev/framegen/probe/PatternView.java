package dev.framegen.probe;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.os.SystemClock;
import android.view.View;

/**
 * v47: a moving pattern inside the app window. The display capture sees the app's own window, so the
 * quality test has real motion even when no video plays on the phone. v46 measured a still screen and
 * learned nothing.
 */
public class PatternView extends View {

    private final Paint paint = new Paint();
    private long lastStep;
    private int offset;

    public PatternView(Context context) {
        super(context);
        paint.setColor(Color.WHITE);
        paint.setStyle(Paint.Style.FILL);
    }

    @Override
    protected void onDraw(Canvas canvas) {
        long now = SystemClock.elapsedRealtime();
        int w = Math.max(1, getWidth());
        if (now - lastStep > 16) {
            // 6 px per tick at 60 Hz. v47 moved 12 px, so three captures two frames apart gave 24
            // px of motion, and the 1/4 search (+-8 px) could not reach it. 6 px keeps the move
            // inside the reach of every chain.
            offset = (offset + 6) % w;
            lastStep = now;
        }
        canvas.drawColor(Color.BLACK);
        for (int i = 0; i < 6; i++) {
            float x = (offset + i * (w / 6f)) % w;
            canvas.drawRect(x, 0, x + 24, getHeight(), paint);
        }
        postInvalidateOnAnimation();
    }
}
