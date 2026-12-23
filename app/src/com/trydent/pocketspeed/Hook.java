package com.trydent.pocketspeed;

import android.app.Activity;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.view.MotionEvent;
import android.webkit.WebView;

import java.io.File;
import java.lang.reflect.Method;

import io.github.libxposed.api.XposedInterface;
import io.github.libxposed.api.XposedModule;

/**
 * Speeds up Pokémon TCG Pocket. The native library multiplies Unity's Time.timeScale by the
 * chosen speed; this class loads it, applies the saved speed and adds the in-game speed button.
 * Settings live in the game's own SharedPreferences, so each Android user (account) has its own.
 */
public class Hook extends XposedModule {
    static final String TAG = "PocketSpeed";
    static final String GAME = "jp.pokemon.pokemontcgp";
    static final String UNITY_ACTIVITY = "com.unity3d.player.UnityPlayerActivity";
    static final String PREFS = "com.trydent.pocketspeed";
    static final String ACTION = "com.trydent.pocketspeed.SET";
    /** Only root/shell/system hold this, so other apps can't drive the receiver. */
    static final String RECEIVER_PERMISSION = "android.permission.DUMP";

    static final float DEFAULT_SPEED = 2f;
    static final float MIN_SPEED = 1f, MAX_SPEED = 100f;

    private static volatile boolean nativeLoaded;

    private String processName;
    private SharedPreferences prefs;
    private boolean enabled, reveal = true, dark, touchSlow = true;
    /** A finger is on the game (touch slowdown holds the game at 1x until it lifts). */
    private boolean touching;
    private float speed = DEFAULT_SPEED;
    private final Handler main = new Handler(Looper.getMainLooper());
    private int lastFrames;
    private long lastFrameChange;
    private SpeedButton button;
    private Activity activity;
    private BroadcastReceiver receiver;

    @Override
    public void onModuleLoaded(ModuleLoadedParam param) {
        processName = param.getProcessName();
    }

    @Override
    public void onPackageLoaded(PackageLoadedParam param) {
        if (!isGameMain(param)) return;
        // Load before Unity does, so LSPosed reports libunity.so's dlopen to native_init's callback.
        loadNative();
    }

    @Override
    public void onPackageReady(PackageReadyParam param) {
        if (!isGameMain(param) || !nativeLoaded) return;
        try {
            install(param.getClassLoader());
            log(Log.INFO, TAG, "hooks installed");
        } catch (Throwable t) {
            log(Log.WARN, TAG, "install failed", t);
        }
    }

    private boolean isGameMain(PackageLoadedParam param) {
        return GAME.equals(param.getPackageName()) && param.isFirstPackage() && GAME.equals(processName);
    }

    private void loadNative() {
        try {
            System.loadLibrary("pocketspeed");
            nativeLoaded = true;
        } catch (Throwable first) {
            // Fallback: the copy the package manager extracted for the module app.
            try {
                String dir = getModuleApplicationInfo().nativeLibraryDir;
                System.load(new File(dir, "libpocketspeed.so").getAbsolutePath());
                nativeLoaded = true;
            } catch (Throwable t) {
                log(Log.ERROR, TAG, "cannot load libpocketspeed.so", t);
            }
        }
    }

    private void install(ClassLoader cl) throws Exception {
        Class<?> act = cl.loadClass(UNITY_ACTIVITY);
        Method onCreate = act.getDeclaredMethod("onCreate", android.os.Bundle.class);
        Method onDestroy = act.getDeclaredMethod("onDestroy");

        hook(onCreate).setExceptionMode(XposedInterface.ExceptionMode.PROTECTIVE).intercept(chain -> {
            Activity a = (Activity) chain.getThisObject();
            loadPrefs(a);
            applySpeed();
            Object r = chain.proceed();  // UnityPlayer is created here (Unity starts)
            attach(a);
            // Unity registers its internal calls on its own thread shortly after this.
            a.getWindow().getDecorView().postDelayed(() -> {
                if (!Native.isActive()) log(Log.WARN, TAG, "Time.timeScale not wrapped; speed has no effect");
            }, 15000);
            return r;
        });
        // Normal speed while a finger is down: the pack-rip swipe (and other drags) are judged in
        // scaled game time, so at high speed they become nearly impossible to execute.
        Method dispatchTouch = Activity.class.getDeclaredMethod("dispatchTouchEvent", MotionEvent.class);
        hook(dispatchTouch).setExceptionMode(XposedInterface.ExceptionMode.PROTECTIVE).intercept(chain -> {
            Object self = chain.getThisObject();
            if (self != null && act.isInstance(self)) onGameTouch((MotionEvent) chain.getArg(0));
            return chain.proceed();
        });
        // News and other text pages are web pages: let the WebView darken them.
        for (Method m : WebView.class.getDeclaredMethods()) {
            if (!m.getName().equals("loadUrl") && !m.getName().equals("loadDataWithBaseURL")) continue;
            hook(m).setExceptionMode(XposedInterface.ExceptionMode.PROTECTIVE).intercept(chain -> {
                darkenWeb((WebView) chain.getThisObject());
                return chain.proceed();
            });
        }
        hook(onDestroy).setExceptionMode(XposedInterface.ExceptionMode.PROTECTIVE).intercept(chain -> {
            detach((Activity) chain.getThisObject());
            return chain.proceed();
        });
    }

    private boolean webDarkened;

    /**
     * Android darkens a page only when the theme around it is dark (the game's is a light one), and a
     * WebView looks at the theme when it is created, so this runs ahead of that.
     */
    private void applyWebTheme(Context c) {
        if (dark == webDarkened) return;
        webDarkened = dark;
        c.getTheme().applyStyle(dark ? android.R.style.Theme_Material_NoActionBar
                : android.R.style.Theme_Material_Light_NoActionBar, true);
    }

    private void darkenWeb(WebView w) {
        w.getSettings().setAlgorithmicDarkeningAllowed(dark);
    }

    private void loadPrefs(Context c) {
        if (prefs != null) return;
        prefs = c.getApplicationContext().getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        enabled = prefs.getBoolean("enabled", false);
        speed = clamp(prefs.getFloat("speed", DEFAULT_SPEED));
        reveal = prefs.getBoolean("reveal", true);
        dark = prefs.getBoolean("dark", false);
        touchSlow = prefs.getBoolean("touchSlow", true);
    }

    private void onGameTouch(MotionEvent e) {
        int a = e.getActionMasked();
        boolean now;
        if (a == MotionEvent.ACTION_DOWN) now = true;
        else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL) now = false;
        else return;
        if (now == touching) return;
        touching = now;
        if (enabled && touchSlow) Native.setSpeed(touching ? 1f : speed);
    }

    private static float clamp(float s) {
        if (Float.isNaN(s)) return DEFAULT_SPEED;
        return Math.max(MIN_SPEED, Math.min(MAX_SPEED, s));
    }

    private void applySpeed() {
        Native.setSpeed(enabled && !(touchSlow && touching) ? speed : 1f);
        Native.setReveal(reveal);
        Native.setDark(dark);
        if (button != null) button.update(enabled, speed, reveal, dark, touchSlow);
    }

    private void setTouchSlow(boolean on) {
        touchSlow = on;
        prefs.edit().putBoolean("touchSlow", on).apply();
        applySpeed();
    }

    private void setDark(boolean on) {
        dark = on;
        prefs.edit().putBoolean("dark", on).apply();
        if (activity != null) applyWebTheme(activity);
        applySpeed();
    }

    private void setReveal(boolean on) {
        reveal = on;
        prefs.edit().putBoolean("reveal", on).apply();
        applySpeed();
        pollReveal.run();
    }

    /** Shows the reveal panel while a solo battle is running (its frame counter keeps moving). */
    private final Runnable pollReveal = new Runnable() {
        @Override
        public void run() {
            main.removeCallbacks(this);
            if (button == null) return;
            int frames = Native.revealFrames();
            long now = SystemClock.uptimeMillis();
            if (frames != lastFrames) {
                lastFrames = frames;
                lastFrameChange = now;
            }
            boolean inBattle = frames != 0 && now - lastFrameChange < 1000;
            button.showReveal(reveal && inBattle ? Native.revealText() : null);
            main.postDelayed(this, 250);
        }
    };

    private void setState(boolean on, float s) {
        enabled = on;
        speed = clamp(s);
        prefs.edit().putBoolean("enabled", enabled).putFloat("speed", speed).apply();
        applySpeed();
    }

    private void attach(Activity a) {
        activity = a;
        webDarkened = false;
        applyWebTheme(a);
        if (button != null) button.remove();
        button = new SpeedButton(a, prefs, new SpeedButton.Listener() {
            @Override public void onToggle() { setState(!enabled, speed); }
            @Override public void onPick(float s) { setState(true, s); }
            @Override public void onRevealToggle() { setReveal(!reveal); }
            @Override public void onDarkToggle() { setDark(!dark); }
            @Override public void onTouchSlowToggle() { setTouchSlow(!touchSlow); }
        });
        button.update(enabled, speed, reveal, dark, touchSlow);
        pollReveal.run();

        if (receiver == null) {
            receiver = new BroadcastReceiver() {
                @Override
                public void onReceive(Context ctx, Intent i) {
                    float s = i.hasExtra("speed") ? i.getFloatExtra("speed", speed) : speed;
                    boolean on = i.getBooleanExtra("enabled", i.hasExtra("speed") || enabled);
                    if (i.hasExtra("speed") || i.hasExtra("enabled")) setState(on, s);
                    if (i.hasExtra("show") && button != null) button.setShown(i.getBooleanExtra("show", true));
                    if (i.hasExtra("reveal")) setReveal(i.getBooleanExtra("reveal", true));
                    if (i.getBooleanExtra("dump", false)) Native.dump();
                    if (i.hasExtra("touchslow")) setTouchSlow(i.getBooleanExtra("touchslow", true));
                    if (i.hasExtra("dark")) setDark(i.getBooleanExtra("dark", true));
                    if (i.getBooleanExtra("uidump", false))
                        Native.dumpUi(new File(ctx.getFilesDir(), "ui-dump.txt").getPath());
                    if (i.hasExtra("uishow")) Native.showUi(i.getStringExtra("uishow"), i.getBooleanExtra("on", true));
                    if (i.hasExtra("matset")) Native.tweakMaterial(i.getStringExtra("matset"));
                    if (i.hasExtra("uiwatch"))
                        Native.watchUi(i.getStringExtra("uiwatch"), new File(ctx.getFilesDir(), "ui-watch-0").getPath());
                    if (i.getBooleanExtra("il2cpp", false)) {
                        String out = new File(ctx.getFilesDir(), "il2cpp-dump.cs").getPath();
                        new Thread(() -> Native.dumpIl2cpp(out), "PocketSpeed-dump").start();
                    }
                }
            };
            a.getApplicationContext().registerReceiver(receiver, new IntentFilter(ACTION), RECEIVER_PERMISSION,
                    new Handler(Looper.getMainLooper()), Context.RECEIVER_EXPORTED);
        }
    }

    private void detach(Activity a) {
        if (activity == a) activity = null;
        if (button != null && button.belongsTo(a)) {
            button.remove();
            button = null;
            main.removeCallbacks(pollReveal);
        }
    }
}
