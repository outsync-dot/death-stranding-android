package ch.plum.wdrecomp;

import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.RelativeLayout;
import android.widget.TextView;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;

/**
 * Runs Death Stranding (Decima, Win64, D3D12) recompiled ahead of time (AOT), or through FEX or the Cranelift JIT:
 * SDL3 hosts the Vulkan surface, input and audio; libmain.so hosts the Win64 runtime,
 * Cranelift ARM64 JIT, XAudio2/WASAPI audio sink, libadrenotools Vulkan loader, and Direct3D 11 via DXVK Native.
 */
public class WdActivity extends SDLActivity {
    private PadView padView;
    private String touchMode = "auto";
    private LinearLayout bootOverlay;
    private TextView bootTitleView, bootSubView;
    private ProgressBar shaderBar;
    private boolean shaderPhase;
    private long lastRateAt, lastPso;
    private double shaderRate;
    private final Handler bootHandler = new Handler(Looper.getMainLooper());
    private final Runnable bootPoll = new Runnable() {
        @Override public void run() {
            if (bootOverlay == null) return;
            long[] st = null;
            try { st = nativeBootStats(); } catch (Throwable ignored) { }
            if (st != null && st.length >= 6 && (st[3] > 0 || shaderPhase)) {
                /* D3D12: the game compiles its pipelines before drawing its first frame */
                long pso = st[3], rt = st[4], total = st[5], quiet = st.length >= 7 ? st[6] : 0;
                /* hide for good once the game draws and the start-up batch is done (all pipelines of
                 * the last launch, or 5 s without a new one): later batches (intro, menus, levels) compile
                 * while the game is on screen, and the box must not cover it */
                if (rt >= 30 && (quiet >= 5000 || (total > 0 && pso >= total))) {
                    bootOverlay.setVisibility(View.GONE);
                    return;
                }
                bootOverlay.setVisibility(View.VISIBLE);
                if (!shaderPhase) {
                    shaderPhase = true;
                    bootTitleView.setText("Compiling shaders");
                    shaderBar.setVisibility(View.VISIBLE);
                }
                long now = android.os.SystemClock.uptimeMillis();
                if (lastRateAt == 0 || now - lastRateAt >= 5000) {
                    if (lastRateAt != 0) shaderRate = (pso - lastPso) * 1000.0 / (now - lastRateAt);
                    lastRateAt = now; lastPso = pso;
                }
                String rate = String.format(java.util.Locale.US, "%.0f/s", shaderRate);
                if (total > 0) {
                    int pct = (int) Math.min(99, pso * 100 / total);
                    shaderBar.setIndeterminate(false);
                    shaderBar.setProgress(pct);
                    String eta = shaderRate > 0.5 && pso < total
                            ? String.format(java.util.Locale.US, ", ~%d min left", Math.max(1, Math.round((total - pso) / shaderRate / 60.0))) : "";
                    bootSubView.setText(String.format(java.util.Locale.US, "%d%%  (%,d / %,d pipelines, %s%s)", pct, pso, total, rate, eta));
                } else {
                    shaderBar.setIndeterminate(true);
                    bootSubView.setText(String.format(java.util.Locale.US, "%,d pipelines (%s) - first launch, total unknown", pso, rate));
                }
                bootHandler.postDelayed(this, 400);
                return;
            }
            if (st != null && st.length >= 3) {
                if (st[2] > 0 && !(st.length >= 6 && "ds".equals(BuildConfig.GAME_ID))) {
                    bootOverlay.setVisibility(View.GONE);
                    return;
                }
                long comp = st[0], cached = st[1];
                if (comp > 0) {
                    bootSubView.setText(getString(R.string.boot_jit_compiling, comp, cached));
                } else if (cached > 0) {
                    bootSubView.setText(getString(R.string.boot_jit_cached, cached));
                }
            }
            bootHandler.postDelayed(this, 400);
        }
    };

    /* FPS meter: frames the game itself finished in the last second (without generated ones) */
    private TextView meter;
    private long meterAt, meterFrames;
    private final Runnable meterPoll = new Runnable() {
        @Override public void run() {
            if (meter == null) return;
            long[] st = null;
            try { st = nativeBootStats(); } catch (Throwable ignored) { }
            long now = android.os.SystemClock.uptimeMillis();
            if (st != null && st.length >= 3) {
                if (meterAt != 0 && now > meterAt)
                    meter.setText(String.format(java.util.Locale.US, "%.0f FPS", (st[2] - meterFrames) * 1000.0 / (now - meterAt)));
                meterAt = now; meterFrames = st[2];
            }
            bootHandler.postDelayed(this, 1000);
        }
    };

    @Override protected String[] getLibraries() {
        return new String[] { "SDL3", "main" };
    }

    static boolean hasBundledAot(android.content.Context ctx) {
        try {
            String[] list = ctx.getAssets().list("aot");
            if (list != null) {
                for (String f : list) {
                    if (f != null && f.endsWith(".bin")) return true;
                }
            }
        } catch (Throwable ignored) { }
        return false;
    }

    static void seedBundledAotCache(android.content.Context ctx, File cacheDir) {
        if (ctx == null || cacheDir == null) return;
        try {
            String[] list = ctx.getAssets().list("aot");
            if (list == null || list.length == 0) return;
            if (!cacheDir.exists()) cacheDir.mkdirs();
            byte[] buf = new byte[262144];
            for (String name : list) {
                if (name == null || !name.endsWith(".bin")) continue;
                File out = new File(cacheDir, name);
                long assetLen = -1;
                try (android.content.res.AssetFileDescriptor afd = ctx.getAssets().openFd("aot/" + name)) {
                    assetLen = afd.getLength();
                } catch (Throwable ignored) { }
                if (out.exists() && assetLen > 0 && out.length() >= assetLen) continue;
                File tmp = new File(cacheDir, name + ".tmp");
                try (InputStream is = ctx.getAssets().open("aot/" + name);
                     FileOutputStream fos = new FileOutputStream(tmp)) {
                    int n;
                    while ((n = is.read(buf)) > 0) fos.write(buf, 0, n);
                }
                if (out.exists()) out.delete();
                if (tmp.renameTo(out)) {
                    Log.i("WDRecomp", "Seeded bundled ARM64 AOT bundle: " + out.getName() + " (" + (out.length() >> 20) + " MiB)");
                }
            }
        } catch (Throwable t) {
            Log.w("WDRecomp", "seedBundledAotCache failed: " + t);
        }
    }

    @Override protected String[] getArguments() {
        String g = getIntent() != null ? getIntent().getStringExtra("game_dir") : null;
        String u = getIntent() != null ? getIntent().getStringExtra("user_dir") : null;
        String userPath = u != null ? u : Launcher.userDir(this).getAbsolutePath();
        seedBundledAotCache(this, new File(userPath, "jit_cache"));
        return new String[] {
            g != null ? g : Launcher.gameDir(this).getAbsolutePath(),
            userPath
        };
    }

    static native void nativeSetPad(int buttons, int lt, int rt, int lx, int ly, int rx, int ry);
    static native void nativeTap(float x, float y);
    static native void nativeLook(float dx, float dy);
    static native void nativeKey(int vk, boolean down);
    static native long[] nativeBootStats();

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        if (mSurface == null) return;
        try { startForegroundService(new android.content.Intent(this, KeepOpen.class)); }
        catch (RuntimeException e) { android.util.Log.w("WDRecomp", "keep open: " + e); }
        android.content.Intent in = getIntent();
        SharedPreferences prefs = getSharedPreferences(Launcher.PREFS, MODE_PRIVATE);
        touchMode = (in != null && in.hasExtra("touch_mode")) ? in.getStringExtra("touch_mode") : prefs.getString(Launcher.PREF_TOUCH, "auto");
        if (mLayout != null) {
            padView = new PadView(this, touchMode);
            mLayout.addView(padView,
                    new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

            /* Non-blocking first-boot JIT compilation indicator; hides automatically on first Vulkan Present */
            bootOverlay = new LinearLayout(this);
            bootOverlay.setOrientation(LinearLayout.HORIZONTAL);
            bootOverlay.setGravity(Gravity.CENTER_VERTICAL);
            bootOverlay.setClickable(false);
            bootOverlay.setFocusable(false);
            int padH = Math.round(18 * getResources().getDisplayMetrics().density);
            int padV = Math.round(12 * getResources().getDisplayMetrics().density);
            bootOverlay.setPadding(padH, padV, padH, padV);
            GradientDrawable bg = new GradientDrawable();
            bg.setColor(Color.argb(205, 12, 16, 22));
            bg.setCornerRadius(14 * getResources().getDisplayMetrics().density);
            bg.setStroke(2, Color.argb(140, 0, 200, 232));
            bootOverlay.setBackground(bg);

            ProgressBar spinner = new ProgressBar(this);
            int spSize = Math.round(28 * getResources().getDisplayMetrics().density);
            LinearLayout.LayoutParams spLp = new LinearLayout.LayoutParams(spSize, spSize);
            spLp.rightMargin = Math.round(14 * getResources().getDisplayMetrics().density);
            bootOverlay.addView(spinner, spLp);

            LinearLayout col = new LinearLayout(this);
            col.setOrientation(LinearLayout.VERTICAL);
            bootTitleView = new TextView(this);
            bootTitleView.setText(R.string.boot_jit_title);
            bootTitleView.setTextColor(Color.WHITE);
            bootTitleView.setTextSize(14f);
            bootSubView = new TextView(this);
            bootSubView.setText(R.string.boot_jit_init);
            bootSubView.setTextColor(Color.argb(210, 200, 205, 215));
            bootSubView.setTextSize(12f);
            col.addView(bootTitleView);
            col.addView(bootSubView);
            shaderBar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
            shaderBar.setMax(100);
            shaderBar.setVisibility(View.GONE);
            col.addView(shaderBar, new LinearLayout.LayoutParams(
                    Math.round(260 * getResources().getDisplayMetrics().density), ViewGroup.LayoutParams.WRAP_CONTENT));
            bootOverlay.addView(col);

            RelativeLayout.LayoutParams olp = new RelativeLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            olp.addRule(RelativeLayout.CENTER_IN_PARENT);
            mLayout.addView(bootOverlay, olp);
            bootHandler.postDelayed(bootPoll, 500);

            if (prefs.getBoolean(Launcher.PREF_METER, Game.E33)) {
                float d = getResources().getDisplayMetrics().density;
                meter = new TextView(this);
                meter.setText("-- FPS");
                meter.setTextColor(Color.WHITE);
                meter.setTextSize(14f);
                meter.setTypeface(android.graphics.Typeface.MONOSPACE, android.graphics.Typeface.BOLD);
                meter.setShadowLayer(4f, 0f, 1f, Color.BLACK);
                meter.setClickable(false);
                meter.setFocusable(false);
                RelativeLayout.LayoutParams mlp = new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                mlp.leftMargin = Math.round(14 * d);
                mlp.topMargin = Math.round(8 * d);
                mLayout.addView(meter, mlp);
                bootHandler.postDelayed(meterPoll, 1000);
            }
        }

        /* Accessible saves in Android/media/<pkg>/saves */
        String saveDir = (in != null && in.hasExtra("save_dir")) ? in.getStringExtra("save_dir") : Launcher.saveDir(this).getAbsolutePath();
        nativeSetenv("W64_SAVEDIR", saveDir);

        /* Graphics preset & FPS cap */
        String preset = (in != null && in.hasExtra("gfx_preset")) ? in.getStringExtra("gfx_preset") : prefs.getString(Launcher.PREF_PRESET, "balanced");
        int fpsCap = (in != null && in.hasExtra("fps_cap")) ? in.getIntExtra("fps_cap", 60) : prefs.getInt(Launcher.PREF_FPS, 60);
        nativeSetenv("W64_GFX_PRESET", preset);
        nativeSetenv("W64_FPS_CAP", String.valueOf(fpsCap));
        /* Frame generation and translator, from the launcher (Launcher.PREF_FG ...). Lossless.dll in the user folder
         * makes android_main.c set HP_FG_DLL (LSFG 3.1); "mako" forces MAKO-FG, "off" turns frame generation off. */
        String fg = prefs.getString(Launcher.PREF_FG, "lsfg");
        if ("off".equals(fg)) nativeSetenv("HP_FG", "0");
        else if ("mako".equals(fg)) nativeSetenv("HP_FG_BACKEND", "1");
        nativeSetenv("HP_FG_PERF", prefs.getBoolean(Launcher.PREF_FG_PERF, false) ? "1" : "0");
        nativeSetenv("HP_FG_FLOW", String.format(java.util.Locale.US, "%.2f", prefs.getInt(Launcher.PREF_FG_FLOW, 100) / 100.0));
        nativeSetenv("W64_GPU_TURBO", prefs.getBoolean(Launcher.PREF_GPU_FULL, true) ? "1" : "0");
        if ("recomp".equals(Game.jit(prefs))) nativeSetenv("W64_RECOMP", getFilesDir().getAbsolutePath());
        if ("fex".equals(Game.jit(prefs))) {
            nativeSetenv("W64_FEX", "1");
        }
        if (!"cranelift".equals(Game.jit(prefs))
                && "fsr4".equals(prefs.getString(Launcher.PREF_UPSCALER, "fsr2"))) nativeSetenv("W64_FSR4", "1");
        String fsrMode = prefs.getString(Launcher.PREF_FSR_MODE, "");
        if (!fsrMode.isEmpty()) nativeSetenv("W64_FSR_MODE", fsrMode);
        if (!Game.E33) nativeSetenv("W64_DS_DRAW_DIST", prefs.getString(Launcher.PREF_DRAW_DIST, "100"));
        if (Game.STEAM) nativeSetenv("W64_STEAM_ACCOUNT_ID", Launcher.saveSet(this));
        nativeSetenv("W64_STEAM_OWNED", Game.STEAM && SteamLogin.owned(this) ? "1" : "0");
        android.view.WindowManager.LayoutParams lp = getWindow().getAttributes();
        /* 120 Hz where the panel has it, for 30 and 60 FPS alike: a frame that is a little late then shows 8 ms later, not 17. */
        lp.preferredRefreshRate = fpsCap <= 60 && has120() ? 120f : fpsCap <= 30 ? 60f : (float) fpsCap;
        getWindow().setAttributes(lp);
        hideBars();

        /* Vulkan driver selection (Auto / Bundled Turnip / System / Custom .zip/.so) */
        File vkTmp = new File(getCacheDir(), "adrenotools");
        vkTmp.mkdirs();
        nativeSetenv("WD_VK_TEMP_DIR", vkTmp.getAbsolutePath());
        File mesaCache = new File(getCacheDir(), "mesa_cache");
        mesaCache.mkdirs();
        nativeSetenv("WD_MESA_CACHE_DIR", mesaCache.getAbsolutePath());
        String vkMode = (in != null && in.hasExtra("vk_driver")) ? in.getStringExtra("vk_driver") : null;
        if ("custom".equals(vkMode)) {
            nativeSetenv("WD_VK_DRIVER", "custom");
            nativeSetenv("WD_VK_DRIVER_DIR", in.getStringExtra("vk_dir"));
            nativeSetenv("WD_VK_DRIVER_LIB", in.getStringExtra("vk_lib"));
            nativeSetenv("WD_VK_DRIVER_NAME", in.getStringExtra("vk_name"));
        } else if (vkMode != null) {
            nativeSetenv("WD_VK_DRIVER", vkMode);
        } else {
            VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, prefs);
            if (cd != null) {
                nativeSetenv("WD_VK_DRIVER", "custom");
                nativeSetenv("WD_VK_DRIVER_DIR", cd.dirPath);
                nativeSetenv("WD_VK_DRIVER_LIB", cd.libName);
                nativeSetenv("WD_VK_DRIVER_NAME", cd.name);
            } else {
                nativeSetenv("WD_VK_DRIVER", prefs.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"));
            }
        }

        /* Internal render resolution scaling (preserving exact device aspect ratio) */
        String resMode = (in != null && in.hasExtra("res_mode")) ? in.getStringExtra("res_mode") : prefs.getString(Launcher.PREF_RES, "720");
        if (!"native".equals(resMode)) {
            int maxW = "540".equals(resMode) ? 960 : "900".equals(resMode) ? 1600 : "1080".equals(resMode) ? 1920 : 1280;
            DisplayMetrics dm = new DisplayMetrics();
            getWindowManager().getDefaultDisplay().getRealMetrics(dm);
            int w = Math.max(dm.widthPixels, dm.heightPixels), h = Math.min(dm.widthPixels, dm.heightPixels);
            if (w > maxW) {
                int sw = maxW, sh = Math.round((float) h * maxW / w / 4f) * 4;
                Log.i("WDRecomp", "render surface " + sw + "x" + sh + " (display " + w + "x" + h + ")");
                mSurface.setLayoutParams(new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
                mSurface.getHolder().setFixedSize(sw, sh);
                nativeSetenv("W64_RENDER_SIZE", sw + "x" + sh);
            }
        }
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        int kc = event.getKeyCode();
        if (kc == KeyEvent.KEYCODE_BACK) {
            if (event.getAction() == KeyEvent.ACTION_DOWN) nativeKey(0x1B /* VK_ESCAPE */, true);
            else if (event.getAction() == KeyEvent.ACTION_UP) nativeKey(0x1B /* VK_ESCAPE */, false);
            return true;
        }
        if ("auto".equals(touchMode) && padView != null && event.getDeviceId() > 0
                && kc != KeyEvent.KEYCODE_VOLUME_UP && kc != KeyEvent.KEYCODE_VOLUME_DOWN && kc != KeyEvent.KEYCODE_VOLUME_MUTE) {
            InputDevice d = event.getDevice();
            if (d != null && ((d.getSources() & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                    || (d.getSources() & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)) {
                padView.hideForGamepad();
            }
        }
        return super.dispatchKeyEvent(event);
    }

    @Override public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if ("auto".equals(touchMode) && padView != null && event.getDeviceId() > 0
                && (event.getSource() & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) {
            padView.hideForGamepad();
        }
        return super.dispatchGenericMotionEvent(event);
    }

    /* The runtime holds the graphics clock up only while the game is on screen */
    private static native void nativeGameVisible(boolean on);
    private static void gameVisible(boolean on) {
        try { nativeGameVisible(on); } catch (UnsatisfiedLinkError e) { /* runtime not loaded */ }
    }
    /** Without this Android may paint its status bar background over the top of the game. */
    private void hideBars() {
        android.view.Window w = getWindow();
        w.setStatusBarColor(Color.TRANSPARENT);
        w.setNavigationBarColor(Color.TRANSPARENT);
        if (android.os.Build.VERSION.SDK_INT >= 29) {
            w.setStatusBarContrastEnforced(false);
            w.setNavigationBarContrastEnforced(false);
        }
        w.getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_LAYOUT_STABLE | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
    }

    @Override public void onWindowFocusChanged(boolean on) {
        super.onWindowFocusChanged(on);
        if (on) hideBars();
    }

    @Override protected void onStart() { super.onStart(); gameVisible(true); }
    @Override protected void onStop() { gameVisible(false); super.onStop(); }

    @Override protected void onDestroy() {
        bootHandler.removeCallbacks(bootPoll);
        super.onDestroy();
        /* Clean native process teardown so relaunch never hits SDL single-window state */
        Process.killProcess(Process.myPid());
    }

    @SuppressWarnings("deprecation")
    private boolean has120() {
        for (android.view.Display.Mode m : getWindowManager().getDefaultDisplay().getSupportedModes())
            if (Math.abs(m.getRefreshRate() - 120f) < 1f) return true;
        return false;
    }
}
