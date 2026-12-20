package com.trydent.pocketspeed;

import android.app.Activity;
import android.content.SharedPreferences;
import android.graphics.PixelFormat;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.IBinder;
import android.text.SpannableStringBuilder;
import android.text.Spanned;
import android.text.style.StyleSpan;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.TextView;

/**
 * Small draggable pill over the game. Tap: speed on/off. Long-press: pick a speed, toggle the
 * battle reveal or dark mode, or hide the pill until the game restarts. Drag: move it; the
 * position is saved per account. During solo battles a reveal panel sits under the pill (tap it
 * to expand).
 *
 * The pill, the picker and the reveal panel are their own non-focusable sub-panel windows on top
 * of the game's window: views added inside Unity's window end up hidden under the game, and a
 * focusable window would pause Unity.
 */
final class SpeedButton {
    interface Listener {
        void onToggle();
        void onPick(float speed);
        void onRevealToggle();
        void onDarkToggle();
        void onTouchSlowToggle();
    }

    static final float[] SPEEDS = {1.25f, 1.5f, 2f, 2.5f, 3f, 4f, 10f, 50f, 100f};
    static final int COLOR_ON = 0xEE1E88E5, COLOR_OFF = 0xAA000000, COLOR_CHIP = 0xEE202020, COLOR_PANEL = 0xCC101010;
    static final long CHOOSER_TIMEOUT_MS = 5000;
    static final int REVEAL_COLLAPSED_DRAWS = 5;

    private final Activity activity;
    private final SharedPreferences prefs;
    private final Listener listener;
    private final WindowManager wm;
    private final View decor;
    private final TextView pill;
    private final WindowManager.LayoutParams pillLp;
    private LinearLayout chooser;
    private boolean pillAdded, shown = true, removed;
    private final View.OnLayoutChangeListener relayout = (v, l, t, r, b, ol, ot, or, ob) -> {
        if (r - l != or - ol || b - t != ob - ot) v.post(this::restorePosition);
    };

    private boolean enabled, revealOn, darkOn, touchSlowOn;
    private float speed;
    private TextView reveal;
    private WindowManager.LayoutParams revealLp;
    private boolean revealAdded, revealExpanded;
    private String revealRaw;
    private float downX, downY;
    private int startX, startY;
    private boolean dragging, longPressed;

    SpeedButton(Activity a, SharedPreferences prefs, Listener listener) {
        this.activity = a;
        this.prefs = prefs;
        this.listener = listener;
        this.wm = a.getWindowManager();
        this.decor = a.getWindow().getDecorView();

        pill = label("");
        pill.setMinWidth(dp(44));
        pill.setPadding(dp(10), dp(6), dp(10), dp(6));
        pill.setOnTouchListener(this::onTouch);
        pillLp = panelParams();
        decor.addOnLayoutChangeListener(relayout);
        addPillWhenReady();
    }

    boolean belongsTo(Activity a) {
        return a == activity;
    }

    void update(boolean on, float s, boolean revealEnabled, boolean darkEnabled, boolean touchSlow) {
        touchSlowOn = touchSlow;
        enabled = on;
        speed = s;
        revealOn = revealEnabled;
        darkOn = darkEnabled;
        pill.setText(on ? format(s) : "1×");
        pill.setBackground(pillBackground(on ? COLOR_ON : COLOR_OFF));
    }

    void setShown(boolean show) {
        hideChooser();
        shown = show;
        pill.setVisibility(show ? View.VISIBLE : View.GONE);
        if (!show) showReveal(null);
    }

    void remove() {
        removed = true;
        hideChooser();
        showReveal(null);
        decor.removeOnLayoutChangeListener(relayout);
        if (pillAdded) {
            pillAdded = false;
            try { wm.removeViewImmediate(pill); } catch (RuntimeException ignored) {}
        }
    }

    // ---- windows ----

    private WindowManager.LayoutParams panelParams() {
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.WRAP_CONTENT, WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.TYPE_APPLICATION_SUB_PANEL,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
                PixelFormat.TRANSLUCENT);
        lp.gravity = Gravity.TOP | Gravity.LEFT;
        lp.setTitle("PocketSpeed");
        return lp;
    }

    /** Sub-panels need the game window's token, which exists once the window is attached. */
    private void addPillWhenReady() {
        if (removed || pillAdded) return;
        IBinder token = decor.getWindowToken();
        if (token == null || decor.getWidth() == 0) {
            decor.postDelayed(this::addPillWhenReady, 100);
            return;
        }
        pillLp.token = token;
        positionFromPrefs();
        try {
            wm.addView(pill, pillLp);
            pillAdded = true;
            pill.setVisibility(shown ? View.VISIBLE : View.GONE);
            pill.post(this::restorePosition);  // again once the pill has its real size
        } catch (RuntimeException e) {
            decor.postDelayed(this::addPillWhenReady, 500);
        }
    }

    private void updatePill() {
        if (pillAdded) wm.updateViewLayout(pill, pillLp);
    }

    // ---- touch ----

    private final Runnable longPress = this::onLongPress;

    private void onLongPress() {
        longPressed = true;
        pill.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS);
        showChooser();
    }

    private boolean onTouch(View v, MotionEvent e) {
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                downX = e.getRawX();
                downY = e.getRawY();
                startX = pillLp.x;
                startY = pillLp.y;
                dragging = longPressed = false;
                pill.postDelayed(longPress, ViewConfiguration.getLongPressTimeout());
                return true;
            case MotionEvent.ACTION_MOVE: {
                float dx = e.getRawX() - downX, dy = e.getRawY() - downY;
                if (!dragging && !longPressed
                        && Math.hypot(dx, dy) > ViewConfiguration.get(activity).getScaledTouchSlop()) {
                    dragging = true;
                    pill.removeCallbacks(longPress);
                    hideChooser();
                }
                if (dragging) moveTo(Math.round(startX + dx), Math.round(startY + dy));
                return true;
            }
            case MotionEvent.ACTION_UP:
                pill.removeCallbacks(longPress);
                if (dragging) savePosition();
                else if (!longPressed) {
                    if (chooser != null) hideChooser();
                    else listener.onToggle();
                }
                return true;
            case MotionEvent.ACTION_CANCEL:
                pill.removeCallbacks(longPress);
                if (dragging) savePosition();
                return true;
        }
        return false;
    }

    // ---- speed chooser ----

    private final Runnable chooserTimeout = this::hideChooser;

    private void showChooser() {
        hideChooser();
        if (!pillAdded) return;
        java.util.List<TextView> chips = new java.util.ArrayList<>();
        for (float s : SPEEDS) {
            TextView chip = label(format(s));
            if (enabled && Math.abs(s - speed) < 0.01f) chip.setBackground(pillBackground(COLOR_ON));
            chip.setOnClickListener(v -> {
                hideChooser();
                listener.onPick(s);
            });
            chips.add(chip);
        }
        TextView rev = label("Reveal");
        if (revealOn) rev.setBackground(pillBackground(COLOR_ON));
        rev.setOnClickListener(v -> {
            hideChooser();
            listener.onRevealToggle();
        });
        chips.add(rev);
        TextView dark = label("Dark");
        if (darkOn) dark.setBackground(pillBackground(COLOR_ON));
        dark.setOnClickListener(v -> {
            hideChooser();
            listener.onDarkToggle();
        });
        chips.add(dark);
        TextView touch = label("1× on touch");
        if (touchSlowOn) touch.setBackground(pillBackground(COLOR_ON));
        touch.setOnClickListener(v -> {
            hideChooser();
            listener.onTouchSlowToggle();
        });
        chips.add(touch);
        TextView hide = label("Hide");
        hide.setAlpha(0.7f);
        hide.setOnClickListener(v -> setShown(false));
        chips.add(hide);

        // Chips flow into as many lines as the game window's width needs.
        LinearLayout row = new LinearLayout(activity);
        row.setOrientation(LinearLayout.VERTICAL);
        row.setPadding(dp(4), dp(4), dp(4), dp(4));
        row.setBackground(pillBackground(COLOR_CHIP));
        int maxLine = Math.max(dp(100), decor.getWidth() - dp(8));
        LinearLayout line = null;
        int lineW = 0;
        for (TextView chip : chips) {
            chip.setPadding(dp(10), dp(6), dp(10), dp(6));
            chip.measure(View.MeasureSpec.UNSPECIFIED, View.MeasureSpec.UNSPECIFIED);
            int cw = chip.getMeasuredWidth();
            if (line == null || lineW + cw > maxLine) {
                line = new LinearLayout(activity);
                line.setOrientation(LinearLayout.HORIZONTAL);
                row.addView(line);
                lineW = 0;
            }
            line.addView(chip);
            lineW += cw;
        }
        if (row.getChildCount() > 1) {
            // Rounded-rect instead of a full pill once it's more than one line tall.
            GradientDrawable bg = new GradientDrawable();
            bg.setColor(COLOR_CHIP);
            bg.setCornerRadius(dp(16));
            row.setBackground(bg);
        }

        // Beside the pill: to the right if it fits, else to the left; vertically centred on it.
        row.measure(View.MeasureSpec.UNSPECIFIED, View.MeasureSpec.UNSPECIFIED);
        int w = row.getMeasuredWidth(), h = row.getMeasuredHeight(), gap = dp(6);
        int x = pillLp.x + pill.getWidth() + gap;
        if (x + w > decor.getWidth()) x = pillLp.x - gap - w;
        WindowManager.LayoutParams lp = panelParams();
        // Exact size: a WRAP_CONTENT window is first measured at the 320dp dialog width, which
        // squeezes wider rows instead of growing the window.
        lp.width = w;
        lp.height = h;
        lp.token = pillLp.token;
        lp.x = Math.max(0, Math.min(x, decor.getWidth() - w));
        lp.y = Math.max(0, Math.min(pillLp.y + (pill.getHeight() - h) / 2, decor.getHeight() - h));
        try {
            wm.addView(row, lp);
            chooser = row;
            pill.postDelayed(chooserTimeout, CHOOSER_TIMEOUT_MS);
        } catch (RuntimeException ignored) {
        }
    }

    private void hideChooser() {
        pill.removeCallbacks(chooserTimeout);
        if (chooser != null) {
            try { wm.removeViewImmediate(chooser); } catch (RuntimeException ignored) {}
            chooser = null;
        }
    }

    // ---- position (saved as fractions of the free space, so it survives resizes) ----

    private void moveTo(int x, int y) {
        pillLp.x = Math.max(0, Math.min(x, decor.getWidth() - pill.getWidth()));
        pillLp.y = Math.max(0, Math.min(y, decor.getHeight() - pill.getHeight()));
        updatePill();
        positionReveal();
    }

    private void positionFromPrefs() {
        float fx = prefs.getFloat("button_x", 0f), fy = prefs.getFloat("button_y", 0.3f);
        int pw = pill.getWidth() > 0 ? pill.getWidth() : dp(44), ph = pill.getHeight() > 0 ? pill.getHeight() : dp(30);
        pillLp.x = Math.round(fx * Math.max(0, decor.getWidth() - pw));
        pillLp.y = Math.round(fy * Math.max(0, decor.getHeight() - ph));
    }

    private void restorePosition() {
        if (dragging || !pillAdded) return;
        positionFromPrefs();
        moveTo(pillLp.x, pillLp.y);
    }

    private void savePosition() {
        dragging = false;
        float w = Math.max(1, decor.getWidth() - pill.getWidth()), h = Math.max(1, decor.getHeight() - pill.getHeight());
        prefs.edit().putFloat("button_x", pillLp.x / w).putFloat("button_y", pillLp.y / h).apply();
    }

    // ---- battle reveal panel ----

    /** Shows the battle state from {@link Native#revealText()}, or hides the panel for null. */
    void showReveal(String raw) {
        if (raw == null || !shown || removed || !pillAdded) {
            revealRaw = null;
            if (revealAdded) {
                revealAdded = false;
                try { wm.removeViewImmediate(reveal); } catch (RuntimeException ignored) {}
            }
            return;
        }
        if (raw.equals(revealRaw) && revealAdded) return;
        revealRaw = raw;
        if (reveal == null) {
            reveal = label("");
            reveal.setTypeface(Typeface.DEFAULT);
            reveal.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
            reveal.setGravity(Gravity.START);
            reveal.setLineSpacing(0, 1.1f);
            reveal.setPadding(dp(10), dp(8), dp(10), dp(8));
            reveal.setMaxWidth(dp(220));
            GradientDrawable bg = new GradientDrawable();
            bg.setColor(COLOR_PANEL);
            bg.setCornerRadius(dp(10));
            reveal.setBackground(bg);
            reveal.setOnClickListener(v -> {
                revealExpanded = !revealExpanded;
                reveal.setText(formatReveal(revealRaw));
            });
            revealLp = panelParams();
        }
        reveal.setText(formatReveal(raw));
        if (!revealAdded) {
            revealLp.token = pillLp.token;
            positionReveal();
            try {
                wm.addView(reveal, revealLp);
                revealAdded = true;
                reveal.post(this::positionReveal);  // clamp once it has its real size
            } catch (RuntimeException ignored) {
            }
        }
    }

    /** Below the pill (above it if there's no room), left-aligned with it. */
    private void positionReveal() {
        if (reveal == null) return;
        int h = reveal.getHeight(), gap = dp(6);
        int y = pillLp.y + pill.getHeight() + gap;
        if (h > 0 && y + h > decor.getHeight()) y = Math.max(0, pillLp.y - gap - h);
        revealLp.x = Math.max(0, Math.min(pillLp.x, decor.getWidth() - Math.max(reveal.getWidth(), 1)));
        revealLp.y = y;
        if (revealAdded) wm.updateViewLayout(reveal, revealLp);
    }

    private CharSequence formatReveal(String raw) {
        String[] deck = {}, cpu = {};
        int cpuDeck = 0;
        for (String line : raw.split("\n")) {
            String[] f = line.split("\t", -1);
            String[] cards = java.util.Arrays.copyOfRange(f, 1, f.length);
            switch (f[0]) {
                case "deck": deck = cards; break;
                case "cpu": cpu = cards; break;
                case "cpudeck": cpuDeck = cards.length; break;
            }
        }
        SpannableStringBuilder sb = new SpannableStringBuilder();
        heading(sb, "CPU hand (" + cpu.length + ")");
        if (cpu.length == 0) sb.append("\n—");
        for (String c : cpu) sb.append("\n").append(c);
        sb.append("\n\n");
        heading(sb, "Your next draws (" + deck.length + " left)");
        int shownDraws = revealExpanded ? deck.length : Math.min(deck.length, REVEAL_COLLAPSED_DRAWS);
        for (int i = 0; i < shownDraws; i++) sb.append("\n").append(String.valueOf(i + 1)).append(". ").append(deck[i]);
        if (shownDraws < deck.length) sb.append("\n+").append(String.valueOf(deck.length - shownDraws)).append(" more (tap)");
        if (deck.length == 0) sb.append("\n—");
        sb.append("\n\nCPU deck: ").append(String.valueOf(cpuDeck));
        return sb;
    }

    private static void heading(SpannableStringBuilder sb, String text) {
        int start = sb.length();
        sb.append(text);
        sb.setSpan(new StyleSpan(Typeface.BOLD), start, sb.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
    }

    // ---- helpers ----

    private TextView label(String text) {
        TextView t = new TextView(activity);
        t.setText(text);
        t.setTextColor(0xFFFFFFFF);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setGravity(Gravity.CENTER);
        t.setIncludeFontPadding(false);
        return t;
    }

    private GradientDrawable pillBackground(int color) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(color);
        d.setCornerRadius(dp(100));
        return d;
    }

    private int dp(float v) {
        return Math.round(v * activity.getResources().getDisplayMetrics().density);
    }

    static String format(float s) {
        String t = (Math.abs(s - Math.round(s)) < 0.001f) ? String.valueOf(Math.round(s))
                : (Math.abs(s * 2 - Math.round(s * 2)) < 0.001f) ? String.format(java.util.Locale.ROOT, "%.1f", s)
                : String.format(java.util.Locale.ROOT, "%.2f", s);
        return t + "×";
    }
}
