package ch.plum.wdrecomp;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ColorFilter;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.text.SpannableString;
import android.text.TextUtils;
import android.text.style.ForegroundColorSpan;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.function.Consumer;
import java.util.function.IntConsumer;

/**
 * Start screen for Death Stranding Android: locates or imports PC game data
 * (including removable SD cards via getExternalFilesDirs), manages Vulkan drivers
 * (Auto / Bundled Turnip / System / Custom .zip/.so), saves, presets, and launches the game.
 */
public class Launcher extends Activity {
    private static final int PICK_FOLDER = 1, PICK_PACK = 2, PICK_DRIVER = 3, EXPORT_LOG = 4, PICK_LSFG = 5, PICK_RECOMP = 6;
    static final String PREFS = "wdrecomp";
    static final String PREF_RES = "res_mode";     // 540 | 720 | 900 | native
    static final String PREF_PRESET = "gfx_preset"; // low | balanced | high
    static final String PREF_FPS = "fps_cap";      // 30 | 60
    static final String PREF_TOUCH = "touch_mode"; // auto | on | off
    static final String PREF_METER = "fps_meter";  // show the game's real frames per second in the corner
    static final String PREF_FG = "fg_mode";        // lsfg | mako | off
    static final String PREF_FG_PERF = "fg_perf";   // false: Lossless quality model, true: performance model
    static final String PREF_FG_FLOW = "fg_flow";   // flow scale in percent: 100 | 75 | 50
    static final String PREF_JIT = "translator2";   // fex (default since 0.1.11) | recomp (needs recomp/librecomp.so) | cranelift

    static final String PREF_GPU_FULL = "gpu_full"; // hold the graphics chip at its top clock while the game is on screen
    static final String PREF_FSR_MODE = "fsr_mode"; // "" (what the game's own menu says) | 0 quality | 1 balanced | 2 performance; for FSR 2 and FSR 4
    static final String PREF_DRAW_DIST = "draw_dist"; // percent of the game's own distance at which objects stop being drawn: 100 | 85 | 75 | 60
    static final String PREF_UPSCALER = "upscaler"; // fsr2 | fsr4 (FSR 4 Lite in place of the game's FSR 2; not with Cranelift)
    static final String PREF_SAVES = "save_set";    // account folder the game keeps its saves in; "1" = made on this device

    /** The player's own Lossless.dll (Lossless Scaling from Steam), in the user folder the runtime reads; never in the APK. */
    static File lsfgDll(android.content.Context a) { return new File(userDir(a), "Lossless.dll"); }

    /** The game keeps each Steam account's saves in a folder named after its number and only opens its own. */
    static List<String> saveSets(android.content.Context a) {
        List<String> out = new ArrayList<>();
        out.add("1");
        File[] dirs = new File(userDir(a), "C/Users/Player/AppData/Local/KojimaProductions/DeathStrandingDC").listFiles();
        if (dirs != null) for (File d : dirs)
            if (d.isDirectory() && d.getName().matches("[1-9][0-9]{0,9}") && !out.contains(d.getName())) out.add(d.getName());
        return out;
    }
    static String saveSet(android.content.Context a) {
        String s = a.getSharedPreferences(PREFS, MODE_PRIVATE).getString(PREF_SAVES, "1");
        return saveSets(a).contains(s) ? s : "1";
    }
    private String saveSetName(String s) { return getString("1".equals(s) ? R.string.saves_here : R.string.saves_steam); }

    private static final int INK = 0xffeef4f6, DIM = 0xffa3b4bc, ICE = 0xff8fd3ea, GOLD = 0xffe3b04b, LINE = 0x33bedce6;
    private static final int[] CATS = { R.string.cat_graphics, R.string.cat_framegen, R.string.cat_controls, R.string.cat_saves, R.string.cat_advanced };

    /** One unit of the layout, which is drawn 540 units high (or 860 wide, on squarer screens). */
    private float u;
    private LandView land;
    private View home, settings;
    private Go go;
    private TextView sub, skip, note, note2, version, back;
    private LinearLayout state, cats, rowBox;
    private ScrollView rowScroll;
    private int cat;
    private boolean busy;       // an import is going on
    private boolean filling;    // the settings rows are being rebuilt
    private String cacheSize = "";
    private android.os.ParcelFileDescriptor packFd;
    private GameImporter importer;
    private final Handler ui = new Handler(Looper.getMainLooper());

    /** All mounted app-specific game directories (internal + removable SD cards). */
    static List<File> allImportDirs(android.content.Context a) {
        List<File> out = new ArrayList<>();
        File[] ext = a.getExternalFilesDirs(null);
        if (ext != null) {
            for (File f : ext) {
                if (f != null && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(f))) {
                    out.add(new File(f, "game"));
                }
            }
        }
        if (out.isEmpty()) {
            File def = a.getExternalFilesDir(null);
            if (def != null) out.add(new File(def, "game"));
        }
        return out;
    }

    /** All mounted OBB directories (internal + removable SD cards). */
    static List<File> allObbDirs(android.content.Context a) {
        List<File> out = new ArrayList<>();
        File[] obbs = a.getObbDirs();
        if (obbs != null) {
            for (File f : obbs) {
                if (f != null && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(f))) {
                    out.add(f);
                }
            }
        }
        return out;
    }

    /** Preferred import destination: mounted volume with the most free space (prefers SD card for 23.5 GB PAK). */
    static File bestImportDir(android.content.Context a) {
        List<File> dirs = allImportDirs(a);
        File best = dirs.get(0);
        long bestFree = GameImporter.freeBytes(best);
        for (int i = 1; i < dirs.size(); i++) {
            File cand = dirs.get(i);
            long free = GameImporter.freeBytes(cand);
            if (free > bestFree) { best = cand; bestFree = free; }
        }
        return best;
    }

    static boolean isSdCard(android.content.Context a, File dir) {
        File[] ext = a.getExternalFilesDirs(null);
        if (ext != null && ext.length > 1) {
            String p = dir.getAbsolutePath();
            for (int i = 1; i < ext.length; i++) {
                if (ext[i] != null && p.startsWith(ext[i].getAbsolutePath())) return true;
            }
        }
        return false;
    }

    /** Locates installed game data across internal storage, removable SD card, and OBB dirs. */
    static File gameDir(android.content.Context a) {
        for (File d : allImportDirs(a)) {
            if (GameImporter.installed(d)) return d;
        }
        for (File o : allObbDirs(a)) {
            if (GameImporter.installed(o)) return o;
        }
        return bestImportDir(a);
    }

    /** Accessible save directory in Android/media/<pkg>/saves with .nomedia (falls back to userDir/steam_saves). */
    @SuppressWarnings("deprecation")
    static File saveDir(android.content.Context a) {
        File[] media = a.getExternalMediaDirs();
        if (media != null && media.length > 0 && media[0] != null
                && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(media[0]))) {
            File s = new File(media[0], "saves");
            s.mkdirs();
            try { new File(media[0], ".nomedia").createNewFile(); } catch (Exception ignored) { }
            return s;
        }
        File fallback = new File(userDir(a), "steam_saves");
        fallback.mkdirs();
        return fallback;
    }

    static File userDir(android.content.Context a) { return new File(a.getExternalFilesDir(null), "user"); }
    static File jitCacheDir(android.content.Context a) { return new File(userDir(a), "jit_cache"); }

    private static long dirSize(File f) {
        if (f == null || !f.exists()) return 0L;
        if (f.isFile()) return f.length();
        File[] list = f.listFiles();
        if (list == null) return 0L;
        long s = 0L;
        for (File c : list) s += dirSize(c);
        return s;
    }

    private static void deleteRecursive(File f) {
        if (f == null || !f.exists()) return;
        File[] list = f.listFiles();
        if (list != null) for (File c : list) deleteRecursive(c);
        f.delete();
    }

    private String defaultPreset() { return "balanced"; }
    private int defaultFps() { return 30; }
    private String defaultRes() { return "720"; }

    /** What runs the game's code with the chosen translator. */
    private int subtitle() {
        String jit = Game.jit(prefs());
        return "fex".equals(jit) ? R.string.subtitle_fex
                : "recomp".equals(jit) && RecompImporter.installed(userDir(this)) ? R.string.subtitle_recomp : R.string.subtitle_jit;
    }

    /** One line of the settings: either something with choices (step) or something to do (act). */
    private static final class Opt {
        String name, note, value;
        boolean on = true;
        IntConsumer step;
        Runnable act;
    }

    private SharedPreferences prefs() { return getSharedPreferences(PREFS, MODE_PRIVATE); }

    private Opt choice(int name, String note, String cur, String[] vals, String[] labels, Consumer<String> set) {
        Opt o = new Opt();
        int at = Math.max(0, Arrays.asList(vals).indexOf(cur));
        o.name = getString(name);
        o.note = note;
        o.value = labels[at];
        o.on = vals.length > 1;
        o.step = d -> set.accept(vals[(at + d + vals.length) % vals.length]);
        return o;
    }

    private Opt action(int name, String note, int value, Runnable act) {
        Opt o = new Opt();
        o.name = getString(name);
        o.note = note;
        o.value = getString(value);
        o.act = act;
        return o;
    }

    private String[] strings(int... ids) {
        String[] s = new String[ids.length];
        for (int i = 0; i < s.length; i++) s[i] = getString(ids[i]);
        return s;
    }

    private void put(String key, String v) { prefs().edit().putString(key, v).apply(); }
    private Consumer<String> to(String key) { return v -> put(key, v); }

    private static final String[] RES = { "540", "720", "900", "1080", "native" };
    private String[] resNames() { return new String[] { "540p", "720p", "900p", "1080p", getString(R.string.res_native) }; }
    private String resName() { return resNames()[Math.max(0, Arrays.asList(RES).indexOf(prefs().getString(PREF_RES, defaultRes())))]; }

    private List<Opt> options(int which) {
        SharedPreferences p = prefs();
        List<Opt> l = new ArrayList<>();
        String jit = Game.jit(p);
        if (which == 0) {
            l.add(choice(R.string.opt_quality, "", p.getString(PREF_PRESET, defaultPreset()), new String[] { "low", "balanced", "high" },
                    strings(R.string.preset_low, R.string.preset_balanced, R.string.preset_high), to(PREF_PRESET)));
            l.add(choice(R.string.opt_res, "", p.getString(PREF_RES, defaultRes()), RES, resNames(), to(PREF_RES)));
            l.add(choice(R.string.opt_fps, getString(R.string.opt_fps_note), String.valueOf(p.getInt(PREF_FPS, defaultFps())), new String[] { "30", "60" },
                    new String[] { "30 FPS", "60 FPS" }, v -> prefs().edit().putInt(PREF_FPS, Integer.parseInt(v)).apply()));
            l.add(choice(R.string.opt_meter, getString(R.string.opt_meter_note), p.getBoolean(PREF_METER, Game.E33) ? "1" : "0", new String[] { "0", "1" },
                    strings(R.string.val_off, R.string.val_on), v -> prefs().edit().putBoolean(PREF_METER, "1".equals(v)).apply()));
            boolean four = !"cranelift".equals(jit);
            if (new File(getApplicationInfo().nativeLibraryDir, "libmlr_fsr4lite.so").isFile())    // not in the public APK
                l.add(choice(R.string.opt_upscaler, getString(four ? R.string.opt_upscaler_note : R.string.opt_upscaler_no), four ? p.getString(PREF_UPSCALER, "fsr2") : "fsr2",
                    four ? new String[] { "fsr2", "fsr4" } : new String[] { "fsr2" }, new String[] { "FSR 2", "FSR 4 Lite" }, to(PREF_UPSCALER)));
            l.add(choice(R.string.opt_fsr_mode, getString(R.string.opt_fsr_mode_note), p.getString(PREF_FSR_MODE, ""), new String[] { "", "0", "1", "2" },
                    strings(R.string.val_ingame, R.string.val_quality, R.string.preset_balanced, R.string.val_performance), to(PREF_FSR_MODE)));
            if (!Game.E33)
                l.add(choice(R.string.opt_draw, getString(R.string.opt_draw_note), p.getString(PREF_DRAW_DIST, "100"), new String[] { "60", "75", "85", "100" },
                        new String[] { "60%", "75%", "85%", "100%" }, to(PREF_DRAW_DIST)));
            l.add(choice(R.string.opt_clock, getString(R.string.opt_clock_note), p.getBoolean(PREF_GPU_FULL, true) ? "full" : "auto", new String[] { "auto", "full" },
                    strings(R.string.val_auto, R.string.val_full), v -> prefs().edit().putBoolean(PREF_GPU_FULL, "full".equals(v)).apply()));
        } else if (which == 1) {
            boolean dll = lsfgDll(this).isFile();
            String fg = p.getString(PREF_FG, "lsfg");
            l.add(choice(R.string.cat_framegen, getString("lsfg".equals(fg) && !dll ? R.string.opt_fg_nodll : R.string.opt_fg_note), fg,
                    new String[] { "off", "mako", "lsfg" }, new String[] { getString(R.string.val_off), "MAKO", "Lossless" }, to(PREF_FG)));
            Opt o = choice(R.string.opt_fg_model, getString(R.string.opt_fg_model_note), p.getBoolean(PREF_FG_PERF, false) ? "1" : "0", new String[] { "0", "1" },
                    strings(R.string.val_quality, R.string.val_performance), v -> prefs().edit().putBoolean(PREF_FG_PERF, "1".equals(v)).apply());
            o.on = "lsfg".equals(fg);
            l.add(o);
            o = choice(R.string.opt_fg_flow, getString(R.string.opt_fg_flow_note), String.valueOf(p.getInt(PREF_FG_FLOW, 100)), new String[] { "50", "75", "100" },
                    new String[] { "50%", "75%", "100%" }, v -> prefs().edit().putInt(PREF_FG_FLOW, Integer.parseInt(v)).apply());
            o.on = !"off".equals(fg);
            l.add(o);
            l.add(action(R.string.opt_dll, dll ? getString(R.string.opt_dll_have, lsfgDll(this).length() / 1048576.0) : getString(R.string.opt_dll_where),
                    dll ? R.string.val_replace : R.string.btn_choose_file, () -> pickFile(PICK_LSFG)));
            if (dll) l.add(action(R.string.opt_dll_remove, "", R.string.val_remove, () -> confirm(R.string.opt_dll_remove, R.string.val_remove, () -> {
                lsfgDll(this).delete();
                say(R.string.opt_dll_removed);
            })));
        } else if (which == 2) {
            l.add(choice(R.string.opt_touch, getString(R.string.opt_touch_note), p.getString(PREF_TOUCH, "auto"), new String[] { "auto", "on", "off" },
                    strings(R.string.val_auto, R.string.val_always, R.string.val_off), to(PREF_TOUCH)));
        } else if (which == 3) {
            List<String> sets = saveSets(this);
            String[] names = new String[sets.size()];
            for (int i = 0; i < names.length; i++) names[i] = saveSetName(sets.get(i));
            l.add(choice(R.string.opt_saves, getString(names.length > 1 ? R.string.opt_saves_note : R.string.opt_saves_one), saveSet(this),
                    sets.toArray(new String[0]), names, to(PREF_SAVES)));
        } else {
            boolean have = RecompImporter.installed(userDir(this));
            if (Game.STEAM && SteamLogin.owned(this)) l.add(action(R.string.steam_account, getString(R.string.steam_ok), R.string.steam_logout, () -> confirm(R.string.steam_account, R.string.steam_logout, () -> {
                prefs().edit().remove(SteamLogin.PREF_OWNER).apply();
                say(R.string.steam_out);
                showHome();
            })));
            else if (Game.STEAM) l.add(action(R.string.steam_account, getString(R.string.steam_note), R.string.steam_login_short, this::askSteamLogin));
            if (RecompileService.available(this)) {
                Opt o = action(RecompileService.unfinished(this) && !RecompileService.running ? R.string.btn_recomp_resume : R.string.btn_recomp_here,
                        RecompileService.running ? getString(R.string.recomp_here_busy, RecompileService.percent) : getString(R.string.opt_recomp_note),
                        RecompileService.running ? R.string.btn_stop : R.string.btn_start, this::recompileClicked);
                o.on = !busy;
                l.add(o);
            }
            Opt o = action(have ? R.string.btn_recomp_again : R.string.btn_recomp, getString(R.string.opt_recomp_pc_note), R.string.btn_choose_file, this::askRecompImport);
            o.on = !busy && !RecompileService.running;
            l.add(o);
            l.add(choice(R.string.opt_jit, getString(R.string.opt_jit_note), jit, have ? new String[] { "recomp", "fex", "cranelift" } : new String[] { "fex", "cranelift" },
                    have ? new String[] { getString(R.string.val_recomp), "FEX-Emu", "Cranelift" } : new String[] { "FEX-Emu", "Cranelift" }, to(PREF_JIT)));
            List<String> modes = new ArrayList<>(Arrays.asList("auto", "turnip", "system"));
            List<String> names = new ArrayList<>(Arrays.asList(strings(R.string.val_auto, R.string.drv_turnip, R.string.drv_system)));
            for (VulkanDriverManager.CustomDriver d : VulkanDriverManager.list(this)) { modes.add("custom:" + d.id); names.add(d.name); }
            l.add(choice(R.string.opt_driver, getString(R.string.opt_driver_note), p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"),
                    modes.toArray(new String[0]), names.toArray(new String[0]), to(VulkanDriverManager.PREF_DRIVER_MODE)));
            l.add(action(R.string.btn_import_driver, getString(R.string.opt_driver_file), R.string.btn_choose_file, () -> pickFile(PICK_DRIVER)));
            VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
            if (cd != null) l.add(action(R.string.btn_remove_driver, cd.name, R.string.val_remove, () -> confirm(R.string.btn_remove_driver, R.string.val_remove, () -> {
                VulkanDriverManager.remove(this, cd.id);
                put(VulkanDriverManager.PREF_DRIVER_MODE, "auto");
                say(R.string.drv_removed);
            })));
            o = action(R.string.opt_drvcheck, getString(R.string.opt_drvcheck_note), R.string.btn_start, this::checkDriver);
            o.on = !checking;
            l.add(o);
            o = action(R.string.btn_import_steam, getString(R.string.opt_steam_note), R.string.btn_import_folder, this::askSteamImport);
            o.on = !busy && !RecompileService.running;
            l.add(o);
            o = action(R.string.opt_pack, getString(R.string.opt_pack_note), R.string.btn_choose_file, this::pickPack);
            o.on = !busy && !RecompileService.running;
            l.add(o);
            if (BuildConfig.LAZY_JIT) l.add(action(R.string.opt_cache, cacheSize, R.string.val_clear, this::clearCache));
            l.add(action(R.string.opt_log, getString(R.string.opt_log_note), R.string.val_copy, this::copyRuntimeLog));
            l.add(action(R.string.opt_log_export, getString(R.string.opt_log_export_note), R.string.val_export, this::exportRuntimeLog));
            l.add(action(R.string.opt_folders, getString(R.string.opt_folders_note), R.string.val_show, this::showFolders));
            l.add(action(R.string.opt_licenses, getString(R.string.opt_licenses_note), R.string.val_show, this::showLicenses));
        }
        return l;
    }

    /** The licence texts from tools/licenses.py, one row per paragraph so that the D-pad can scroll them. */
    private void showLicenses() {
        String all;
        try (java.io.InputStream in = getAssets().open("licenses.txt")) {
            java.io.ByteArrayOutputStream b = new java.io.ByteArrayOutputStream();
            byte[] part = new byte[65536];
            for (int n; (n = in.read(part)) > 0; ) b.write(part, 0, n);
            all = b.toString("UTF-8");
        } catch (Exception e) { all = String.valueOf(e.getMessage()); }
        android.widget.ListView list = new android.widget.ListView(this);
        list.setAdapter(new android.widget.ArrayAdapter<>(this, android.R.layout.simple_list_item_1, all.trim().split("\\n\\s*\\n")) {
            @Override public View getView(int i, View v, android.view.ViewGroup g) {
                TextView t = (TextView) super.getView(i, v, g);
                t.setTextSize(13);
                t.setMinHeight(0);
                return t;
            }
        });
        new AlertDialog.Builder(this).setTitle(R.string.opt_licenses).setView(list).setPositiveButton(R.string.btn_close, null).show();
    }

    private void confirm(int title, int yes, Runnable r) {
        new AlertDialog.Builder(this).setTitle(title).setPositiveButton(yes, (d, w) -> { r.run(); showOptions(); })
                .setNegativeButton(R.string.btn_cancel, null).show();
    }

    private File[] caches() {
        File u = userDir(this);
        return new File[] { jitCacheDir(this), new File(u, "dxvk_cache"), new File(u, "mesa_cache"), new File(getCacheDir(), "mesa_cache"),
                new File(u, "app_process64.dxvk-cache"), new File(u, "vk_pipeline.cache") };
    }

    private void measureCache() {
        long bytes = 0;
        for (File f : caches()) bytes += dirSize(f);
        cacheSize = bytes <= 0L ? getString(R.string.status_jit_cache_empty) : String.format(Locale.getDefault(), "%.0f MB", bytes / 1048576.0);
    }

    private void clearCache() {
        for (File f : caches()) deleteRecursive(f);
        measureCache();
        say(R.string.status_jit_cache_cleared);
    }

    private String readSmallFile(File f) {
        if (!f.isFile()) return "";
        try (FileInputStream fis = new FileInputStream(f)) {
            byte[] b = new byte[(int) Math.min(f.length(), 4096)];
            int n = fis.read(b);
            return n > 0 ? new String(b, 0, n, StandardCharsets.UTF_8).trim() : "";
        } catch (Exception e) {
            return "";
        }
    }

    private void appendDiagnosticHeader(StringBuilder sb) {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        sb.append("=== Death Stranding Android Diagnostic Header ===\n");
        sb.append("App: v").append(BuildConfig.VERSION_NAME)
          .append(" (code ").append(BuildConfig.VERSION_CODE)
          .append(")\n").append(getString(subtitle())).append('\n');
        sb.append("Device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
          .append(" (Android ").append(Build.VERSION.RELEASE).append(" / API ").append(Build.VERSION.SDK_INT);
        if (Build.VERSION.SDK_INT >= 31 && Build.SOC_MODEL != null && !Build.SOC_MODEL.isEmpty()) {
            sb.append(" / SoC ").append(Build.SOC_MODEL);
        }
        sb.append(")\n");
        sb.append("Launcher Settings: res=").append(p.getString(PREF_RES, defaultRes()))
          .append(" preset=").append(p.getString(PREF_PRESET, defaultPreset()))
          .append(" fps=").append(p.getInt(PREF_FPS, defaultFps()))
          .append(" driver=").append(p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"))
          .append(" touch=").append(p.getString(PREF_TOUCH, "auto")).append('\n');
        VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
        if (cd != null) {
            sb.append("Custom Vulkan Driver: ").append(cd.name).append(" (").append(cd.dirPath).append('/').append(cd.libName).append(")\n");
        }
        String lastDiag = readSmallFile(new File(userDir(this), "last_diag.txt"));
        if (!lastDiag.isEmpty()) {
            sb.append(lastDiag).append('\n');
        } else {
            String gpuModel = readSmallFile(new File("/sys/class/kgsl/kgsl-3d0/gpu_model"));
            if (!gpuModel.isEmpty()) sb.append("GPU: ").append(gpuModel).append('\n');
        }
        sb.append("GameDir: ").append(gameDir(this).getAbsolutePath()).append('\n');
        sb.append("=================================================\n");
    }

    private void appendTailFiltered(StringBuilder sb, File f, long maxBytes, String tag) {
        if (!f.isFile()) { sb.append("(not present)\n"); return; }
        long len = f.length();
        if (len <= 0L) { sb.append("(empty)\n"); return; }
        try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "r")) {
            int cap = (int) Math.min(len, maxBytes);
            if (len > cap) {
                raf.seek(len - cap);
                sb.append("[").append(tag).append("] truncated first ").append((len - cap) / 1024L).append(" KB of ").append(f.getName()).append('\n');
            }
            byte[] buf = new byte[cap];
            raf.readFully(buf);
            String text = new String(buf, StandardCharsets.UTF_8);
            String[] lines = text.split("\n");
            int start = len > cap && lines.length > 1 ? 1 : 0;
            int suppressed = 0;
            for (int i = start; i < lines.length; i++) {
                String line = lines[i];
                /* Collapse repetitive teardown/DXGI query spam so real errors stay visible */
                if (!line.startsWith("[wd-start] ") && (line.contains("Unknown interface query") || line.contains("DeleteCriticalSection")
                        || line.contains("VirtualFree") || line.startsWith("warn:  hp: fence sync"))) {
                    suppressed++;
                    continue;
                }
                sb.append(line).append('\n');
            }
            if (suppressed > 0) sb.append("[").append(tag).append("] filtered ").append(suppressed).append(" noisy lines\n");
        } catch (Exception e) {
            sb.append("[").append(tag).append("] read error (").append(f.getName()).append("): ").append(e.getMessage()).append('\n');
        }
    }

    private void copyRuntimeLog() {
        StringBuilder sb = new StringBuilder();
        appendDiagnosticHeader(sb);
        File logFile = new File(userDir(this), "runtime.log");
        boolean hasLog = logFile.isFile() && logFile.length() > 0L;
        if (hasLog) {
            appendTailFiltered(sb, logFile, 256L * 1024L, "copy-log");
        }
        File errFile = new File(userDir(this), "stderr.log");
        if (errFile.isFile() && errFile.length() > 0L) {
            String errTail = readSmallFile(errFile);
            if (!errTail.isEmpty()) {
                sb.append("\n--- stderr / JIT ---\n").append(errTail).append('\n');
            }
        }
        String out = scrub(sb.toString());
        ClipboardManager cm = (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
        if (cm != null) {
            cm.setPrimaryClip(ClipData.newPlainText("wd-runtime.log", out));
            if (hasLog) say(getString(R.string.status_log_copied, Math.max(1, out.length() / 1024)));
            else say(R.string.status_log_empty);
        }
    }

    private boolean checking;

    /** Runs DriverCheck in its own process and shows how it ended: the report ends in "RESULT:" unless the driver crashed. */
    private void checkDriver() {
        File rep = DriverCheck.report(this);
        rep.delete();
        checking = true;
        say(R.string.drvcheck_busy);
        startService(new Intent(this, DriverCheck.class));
        new Thread(() -> {
            String all = "";
            long last = System.currentTimeMillis(), size = -1;
            while (!all.contains("\nRESULT: ") && System.currentTimeMillis() - last < 25000L) {
                android.os.SystemClock.sleep(400);
                if (rep.length() != size) { size = rep.length(); last = System.currentTimeMillis(); }
                StringBuilder sb = new StringBuilder();
                appendTailFiltered(sb, rep, 512L * 1024L, "driver-check");
                all = sb.toString();
            }
            int at = all.indexOf("\nRESULT: ");
            String end;
            if (at >= 0) end = all.substring(at + 9).trim();
            else {
                String[] lines = all.trim().split("\n");
                end = getString(R.string.drvcheck_stopped, lines[lines.length - 1].trim());
            }
            StringBuilder no = new StringBuilder();
            for (String line : all.split("\n")) if (line.contains("<-")) no.append(line.replaceAll("\\s+NO\\s+<-", ":").trim()).append('\n');
            ui.post(() -> {
                checking = false;
                if (isFinishing()) return;
                showOptions();
                new AlertDialog.Builder(this).setTitle(R.string.opt_drvcheck).setMessage(end + (no.length() > 0 ? "\n\n" + no : ""))
                        .setPositiveButton(R.string.opt_log_export, (d, w) -> exportRuntimeLog()).setNegativeButton(R.string.btn_close, null).show();
            });
        }, "driver-check-wait").start();
    }

    /** Logs are for posting in public: no Steam account in them (the number, or the 64-bit ID in either base). */
    private String scrub(String s) {
        s = s.replaceAll("7656119[0-9]{10}", "<steam id>").replaceAll("(?i)(0x)?0?1100001[0-9a-f]{8}\\b", "<steam id>");
        for (String id : saveSets(this)) if (id.length() >= 5 && id.matches("[0-9]+")) s = s.replace(id, "<steam account>");
        return s;
    }

    /** How the last runs of the app's processes ended, as Android saw it: crashes, out of memory, not responding. */
    private void appendExits(StringBuilder sb) {
        if (Build.VERSION.SDK_INT < 30) return;
        sb.append("\n=== how earlier runs ended ===\n");
        try {
            android.app.ActivityManager am = (android.app.ActivityManager) getSystemService(ACTIVITY_SERVICE);
            java.text.SimpleDateFormat day = new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US);
            for (android.app.ApplicationExitInfo x : am.getHistoricalProcessExitReasons(null, 0, 12))
                sb.append(day.format(new java.util.Date(x.getTimestamp()))).append(' ').append(x.getProcessName())
                  .append(": reason ").append(x.getReason()).append(", status ").append(x.getStatus())
                  .append(", memory ").append(x.getRss() / 1024).append(" MB, ").append(x.getDescription()).append('\n');
        } catch (Exception e) { sb.append("(unavailable: ").append(e.getMessage()).append(")\n"); }
    }

    private String buildExportLog() {
        StringBuilder sb = new StringBuilder(65536);
        appendDiagnosticHeader(sb);
        File u = userDir(this);
        android.app.ActivityManager.MemoryInfo mem = new android.app.ActivityManager.MemoryInfo();
        ((android.app.ActivityManager) getSystemService(ACTIVITY_SERVICE)).getMemoryInfo(mem);
        sb.append("Memory: ").append(mem.totalMem >> 20).append(" MB, free ").append(mem.availMem >> 20).append(" MB\n");
        appendExits(sb);
        for (String n : new String[] { "driver_report.txt", "driver_check.log", "driver_check_vkd3d.log", "vkd3d.log", "runtime.log", "runtime.prev.log" }) {
            sb.append("\n=== ").append(n).append(" ===\n");
            appendTailFiltered(sb, new File(u, n), n.startsWith("runtime") ? 2L * 1024L * 1024L : 512L * 1024L, "export-log");
        }

        File errFile = new File(u, "stderr.log");
        if (errFile.isFile() && errFile.length() > 0L) {
            sb.append("\n=== stderr.log ===\n");
            appendTailFiltered(sb, errFile, 512L * 1024L, "export-log");
        }

        File[] extras = u.listFiles((dir, name) -> {
            String lo = name.toLowerCase(Locale.US);
            return lo.startsWith("crash") || lo.startsWith("stopdump") || lo.startsWith("port-last-trap")
                    || lo.endsWith("_d3d11.log") || lo.endsWith(".dmp.txt");
        });
        if (extras != null && extras.length > 0) {
            java.util.Arrays.sort(extras, (a, b) -> Long.compare(b.lastModified(), a.lastModified()));
            int count = Math.min(extras.length, 4);
            for (int i = 0; i < count; i++) {
                if (!extras[i].isFile() || extras[i].length() <= 0L) continue;
                sb.append("\n=== ").append(extras[i].getName()).append(" ===\n");
                appendTailFiltered(sb, extras[i], 256L * 1024L, "export-log");
            }
        }

        sb.append("\n=== logcat (recent process lines) ===\n");
        try {
            Process proc = new ProcessBuilder("logcat", "-d", "-t", "1500")
                    .redirectErrorStream(true).start();
            try (BufferedReader br = new BufferedReader(new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                int totalChars = 0;
                while ((line = br.readLine()) != null && totalChars < 262144) {
                    sb.append(line).append('\n');
                    totalChars += line.length() + 1;
                }
            }
            proc.destroy();
        } catch (Exception e) {
            sb.append("(logcat unavailable: ").append(e.getMessage()).append(")\n");
        }
        return scrub(sb.toString());
    }

    private void exportRuntimeLog() {
        String ts = new java.text.SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new java.util.Date());
        Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("text/plain");
        i.putExtra(Intent.EXTRA_TITLE, "death-stranding-log-" + ts + ".txt");
        try {
            startActivityForResult(i, EXPORT_LOG);
        } catch (Exception e) {
            say(getString(R.string.status_log_export_failed, String.valueOf(e.getMessage())));
        }
    }

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        if (!isTaskRoot() && Intent.ACTION_MAIN.equals(getIntent().getAction())
                && getIntent().hasCategory(Intent.CATEGORY_LAUNCHER)) {
            finish();
            return;
        }
        for (File d : allImportDirs(this)) d.mkdirs();
        userDir(this).mkdirs();
        saveDir(this);

        buildScreens();
        refresh();
        if (getIntent().getBooleanExtra("autostart", false) && GameImporter.installed(gameDir(this))) {
            startGame();
        }
    }

    private int px(float units) { return Math.round(units * u); }

    private TextView text(String s, float size, int color, String family) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_PX, size * u);
        t.setTextColor(color);
        t.setTypeface(Typeface.create(family, Typeface.NORMAL));
        t.setIncludeFontPadding(false);
        return t;
    }

    private static LinearLayout.LayoutParams lp(int w, int h, int top) {
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(w, h);
        p.topMargin = top;
        return p;
    }

    private LinearLayout box(int orientation) {
        LinearLayout l = new LinearLayout(this);
        l.setOrientation(orientation);
        return l;
    }

    /** What is selected: a soft blue glow, and a line on the left for menu entries. */
    private final class Glow extends Drawable {
        private final Paint paint = new Paint();
        private final boolean row;
        private boolean lit, chosen;
        Glow(boolean row) { this.row = row; }
        @Override public boolean isStateful() { return true; }
        @Override protected boolean onStateChange(int[] st) {
            lit = chosen = false;
            for (int x : st) {
                if (x == android.R.attr.state_focused || x == android.R.attr.state_pressed) lit = true;
                if (x == android.R.attr.state_selected) chosen = true;
            }
            invalidateSelf();
            return true;
        }
        @Override public void draw(Canvas c) {
            Rect b = getBounds();
            if (lit) {
                paint.setColor(0xff000000);
                paint.setShader(new LinearGradient(b.left, 0, b.right, 0, 0x388fd3ea, row ? 0x388fd3ea : 0x008fd3ea, Shader.TileMode.CLAMP));
                c.drawRect(b, paint);
                paint.setShader(null);
            }
            if (row) { paint.setColor(LINE); c.drawRect(b.left, b.bottom - Math.max(1, px(1)), b.right, b.bottom, paint); }
            else if (lit || chosen) { paint.setColor(ICE); c.drawRect(b.left, b.top, b.left + px(2), b.bottom, paint); }
        }
        @Override public void setAlpha(int a) { }
        @Override public void setColorFilter(ColorFilter f) { }
        @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
    }

    /** The big button: the next step, or how far a job is. */
    private final class Go extends LinearLayout {
        final TextView big, small;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private int done = -1;       // of 1000; -1 = a plain button
        Go() {
            super(Launcher.this);
            setGravity(Gravity.CENTER_VERTICAL);
            setWillNotDraw(false);
            setPadding(px(28), 0, px(28), 0);
            setFocusable(true);
            setClickable(true);
            setFocusedByDefault(true);
            setDefaultFocusHighlightEnabled(false);
            big = text("", 24, INK, "sans-serif-medium");
            big.setMaxLines(1);
            big.setGravity(Gravity.CENTER_VERTICAL);
            big.setAutoSizeTextTypeUniformWithConfiguration(px(14), px(24), 1, TypedValue.COMPLEX_UNIT_PX);
            small = text("", 14, INK, "sans-serif");
            small.setPadding(px(12), 0, 0, 0);
            addView(big, new LayoutParams(0, px(34), 1));
            addView(small);
        }
        void show(String a, String b, int of1000) {
            done = of1000;
            big.setText(a);
            small.setText(b);
            int c = done < 0 ? 0xff17120a : INK;
            big.setTextColor(c);
            small.setTextColor(c);
            invalidate();
        }
        @Override protected void drawableStateChanged() { super.drawableStateChanged(); invalidate(); }
        @Override protected void onDraw(Canvas c) {
            float in = px(4), r = px(4), w = getWidth(), h = getHeight();
            if (isFocused()) {
                paint.setStyle(Paint.Style.STROKE);
                paint.setStrokeWidth(px(2));
                paint.setColor(INK);
                c.drawRoundRect(px(1), px(1), w - px(1), h - px(1), r + px(2), r + px(2), paint);
                paint.setStyle(Paint.Style.FILL);
            }
            paint.setColor(done < 0 ? isPressed() ? 0xffc4963a : GOLD : 0xd9141f25);
            c.drawRoundRect(in, in, w - in, h - in, r, r, paint);
            if (done > 0) {
                paint.setColor(0x61e3b04b);
                c.drawRoundRect(in, in, in + (w - 2 * in) * done / 1000, h - in, r, r, paint);
            }
        }
    }

    private TextView link(String s, Runnable r) {
        TextView t = text(s, 18, INK, "sans-serif-light");
        t.setGravity(Gravity.CENTER_VERTICAL);
        t.setPadding(px(24), 0, px(24), 0);
        t.setBackground(new Glow(false));
        t.setFocusable(true);
        t.setDefaultFocusHighlightEnabled(false);
        t.setOnClickListener(v -> r.run());
        return t;
    }

    private void buildScreens() {
        android.util.DisplayMetrics m = new android.util.DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(m);
        u = Math.min(Math.min(m.widthPixels, m.heightPixels) / 540f, Math.max(m.widthPixels, m.heightPixels) / 860f);

        FrameLayout root = new FrameLayout(this);
        land = new LandView(this);
        root.addView(land);

        // start screen
        LinearLayout h = box(LinearLayout.VERTICAL);
        h.setPadding(px(56), px(40), px(56), px(18));
        h.setClipToPadding(false);
        h.addView(text(getString(R.string.title), 44, INK, "sans-serif-light"));
        sub = text("", 14, DIM, "sans-serif");
        h.addView(sub, lp(-1, -2, px(8)));
        h.addView(new View(this), new LinearLayout.LayoutParams(1, 0, 1));
        go = new Go();
        LinearLayout.LayoutParams gp = lp(px(388), px(76), 0);
        gp.leftMargin = -px(4);
        h.addView(go, gp);
        skip = link(getString(R.string.btn_play_without), this::startGame);
        h.addView(skip, lp(px(380), px(44), px(8)));
        h.addView(link(getString(R.string.settings), () -> showSettings(true)), lp(px(380), px(44), px(4)));
        h.addView(link(getString(R.string.btn_how_to), this::showInstructions), lp(px(380), px(44), 0));
        note = text("", 14, INK, "sans-serif");
        note.setMaxLines(3);
        note.setEllipsize(TextUtils.TruncateAt.END);
        h.addView(note, lp(px(620), -2, px(8)));
        h.addView(new View(this), new LinearLayout.LayoutParams(1, 0, 1));
        state = box(LinearLayout.HORIZONTAL);
        h.addView(state, lp(-1, -2, px(8)));
        version = text("", 13, DIM, "sans-serif");
        h.addView(version, lp(-1, px(24), px(16)));
        version.setGravity(Gravity.CENTER_VERTICAL);
        home = h;
        root.addView(home);

        // settings
        FrameLayout f = new FrameLayout(this);
        FrameLayout.LayoutParams p = new FrameLayout.LayoutParams(-2, -2);
        p.leftMargin = px(56);
        p.topMargin = px(44);
        f.addView(text(getString(R.string.settings), 32, INK, "sans-serif-light"), p);
        cats = box(LinearLayout.VERTICAL);
        for (int i = 0; i < CATS.length; i++) {
            final int at = i;
            TextView t = link(getString(CATS[i]), () -> pick(at));
            t.setPadding(px(18), 0, px(8), 0);
            t.setOnFocusChangeListener((v, on) -> { if (on && !filling && cat != at) pick(at); });
            t.setOnKeyListener((v, key, e) -> {
                if (key == KeyEvent.KEYCODE_DPAD_RIGHT || key == KeyEvent.KEYCODE_DPAD_CENTER || key == KeyEvent.KEYCODE_ENTER) {
                    if (e.getAction() == KeyEvent.ACTION_DOWN && rowBox.getChildCount() > 0) rowBox.getChildAt(0).requestFocus();
                    return true;
                }
                return move(cats, v, key, e) || key == KeyEvent.KEYCODE_DPAD_LEFT;
            });
            cats.addView(t, new LinearLayout.LayoutParams(-1, px(48)));
        }
        p = new FrameLayout.LayoutParams(px(230), -2);
        p.leftMargin = px(56);
        p.topMargin = px(108);
        f.addView(cats, p);
        rowBox = box(LinearLayout.VERTICAL);
        rowScroll = new ScrollView(this);
        rowScroll.setVerticalScrollBarEnabled(false);
        rowScroll.setFocusable(false);
        rowScroll.addView(rowBox);
        p = new FrameLayout.LayoutParams(-1, -1);
        p.leftMargin = px(316);
        p.rightMargin = px(56);
        p.topMargin = px(104);
        p.bottomMargin = px(56);
        f.addView(rowScroll, p);
        note2 = text("", 14, INK, "sans-serif");
        note2.setMaxLines(2);
        note2.setEllipsize(TextUtils.TruncateAt.END);
        note2.setGravity(Gravity.CENTER_VERTICAL);
        p = new FrameLayout.LayoutParams(-1, px(40), Gravity.BOTTOM);
        p.leftMargin = px(56);
        p.rightMargin = px(190);
        p.bottomMargin = px(8);
        f.addView(note2, p);
        back = text(getString(R.string.hint_back), 14, DIM, "sans-serif");
        back.setGravity(Gravity.CENTER);
        back.setOnClickListener(v -> showSettings(false));
        back.setFocusable(false);
        p = new FrameLayout.LayoutParams(px(120), px(44), Gravity.BOTTOM | Gravity.END);
        p.rightMargin = px(40);
        p.bottomMargin = px(6);
        f.addView(back, p);
        settings = f;
        settings.setVisibility(View.GONE);
        root.addView(settings);
        setContentView(root);

        android.view.WindowManager.LayoutParams wl = getWindow().getAttributes();
        wl.layoutInDisplayCutoutMode = android.view.WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        getWindow().setAttributes(wl);
        hideBars();
    }

    @SuppressWarnings("deprecation")
    private void hideBars() {
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_LAYOUT_STABLE | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
    }

    @Override public void onWindowFocusChanged(boolean on) {
        super.onWindowFocusChanged(on);
        if (on && land != null) hideBars();
    }

    /** Up and down stay inside their list. */
    private static boolean move(LinearLayout list, View v, int key, KeyEvent e) {
        if (key != KeyEvent.KEYCODE_DPAD_UP && key != KeyEvent.KEYCODE_DPAD_DOWN) return false;
        int to = list.indexOfChild(v) + (key == KeyEvent.KEYCODE_DPAD_DOWN ? 1 : -1);
        if (e.getAction() == KeyEvent.ACTION_DOWN && to >= 0 && to < list.getChildCount()) list.getChildAt(to).requestFocus();
        return true;
    }

    private void showSettings(boolean on) {
        say("");
        home.setVisibility(on ? View.GONE : View.VISIBLE);
        settings.setVisibility(on ? View.VISIBLE : View.GONE);
        land.setDim(on ? .72f : 0);
        if (on) { measureCache(); pick(cat); cats.getChildAt(cat).requestFocus(); }
        else { showHome(); go.requestFocus(); }
    }

    @Override public void onBackPressed() {
        if (settings == null || settings.getVisibility() != View.VISIBLE) { super.onBackPressed(); return; }
        View f = getCurrentFocus();
        if (f != null && f.getParent() == rowBox) cats.getChildAt(cat).requestFocus();
        else showSettings(false);
    }

    private void pick(int which) {
        cat = which;
        for (int i = 0; i < CATS.length; i++) {
            cats.getChildAt(i).setSelected(i == which);
            ((TextView) cats.getChildAt(i)).setTextColor(i == which ? INK : DIM);
        }
        showOptions();
        rowScroll.scrollTo(0, 0);
    }

    private final class Row extends LinearLayout {
        final TextView name = text("", 17, INK, "sans-serif"), info = text("", 13, DIM, "sans-serif"), value = text("", 16, ICE, "sans-serif");
        Opt opt;
        Row() {
            super(Launcher.this);
            setGravity(Gravity.CENTER_VERTICAL);
            setMinimumHeight(px(58));
            setPadding(px(16), px(8), px(4), px(8));
            setBackground(new Glow(true));
            setFocusable(true);
            setDefaultFocusHighlightEnabled(false);
            LinearLayout left = box(LinearLayout.VERTICAL);
            left.addView(name);
            left.addView(info, lp(-1, -2, px(4)));
            addView(left, new LayoutParams(0, -2, 1));
            value.setMaxWidth(px(280));
            value.setSingleLine();
            value.setEllipsize(TextUtils.TruncateAt.END);
            addView(value);
            setOnClickListener(v -> run(1));
            setOnFocusChangeListener((v, on) -> bind(opt));
            setOnKeyListener((v, key, e) -> {
                if (key == KeyEvent.KEYCODE_DPAD_LEFT || key == KeyEvent.KEYCODE_DPAD_RIGHT) {
                    if (e.getAction() != KeyEvent.ACTION_DOWN) return true;
                    if (opt.step != null) run(key == KeyEvent.KEYCODE_DPAD_RIGHT ? 1 : -1);
                    else if (key == KeyEvent.KEYCODE_DPAD_LEFT) cats.getChildAt(cat).requestFocus();
                    return true;
                }
                return move(rowBox, v, key, e);
            });
        }
        void bind(Opt o) {
            opt = o;
            setAlpha(o.on ? 1 : .4f);
            name.setText(o.name);
            info.setText(o.note);
            info.setVisibility(o.note.isEmpty() ? View.GONE : View.VISIBLE);
            boolean arrows = o.step != null && o.on;
            SpannableString t = new SpannableString("\u2039  " + o.value + "  \u203a");
            if (!arrows || !isFocused()) {
                t.setSpan(new ForegroundColorSpan(0), 0, 1, 0);
                t.setSpan(new ForegroundColorSpan(0), t.length() - 1, t.length(), 0);
            }
            value.setText(t);
        }
        private void run(int d) {
            if (!opt.on) return;
            if (opt.step != null) opt.step.accept(d); else opt.act.run();
            showOptions();
        }
    }

    /** Fills the settings rows; a row that stays keeps the focus. */
    private void showOptions() {
        if (settings == null || settings.getVisibility() != View.VISIBLE) return;
        List<Opt> l = options(cat);
        filling = true;
        while (rowBox.getChildCount() > l.size()) {
            View last = rowBox.getChildAt(rowBox.getChildCount() - 1);
            if (last.isFocused() && l.size() > 0) rowBox.getChildAt(l.size() - 1).requestFocus();
            rowBox.removeView(last);
        }
        for (int i = 0; i < l.size(); i++) {
            if (i == rowBox.getChildCount()) rowBox.addView(new Row());
            ((Row) rowBox.getChildAt(i)).bind(l.get(i));
        }
        filling = false;
    }

    private void say(int id) { say(getString(id)); }
    private void say(CharSequence s) {
        note.setText(s);
        note2.setText(s);
        note.setVisibility(s.length() == 0 ? View.GONE : View.VISIBLE);
    }

    private void fact(int name, String value, boolean todo) {
        LinearLayout b = box(LinearLayout.VERTICAL);
        View line = new View(this);
        line.setBackgroundColor(LINE);
        b.addView(line, new LinearLayout.LayoutParams(-1, Math.max(1, px(1))));
        b.addView(text(getString(name), 13, DIM, "sans-serif"), lp(-2, -2, px(8)));
        b.addView(text(value, 15, todo ? GOLD : INK, "sans-serif"), lp(-2, -2, px(5)));
        b.setMinimumWidth(px(140));
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(-2, -2);
        p.rightMargin = px(32);
        state.addView(b, p);
    }

    private boolean canRecompile() {
        try {
            return RecompileService.available(this) && GameImporter.testedVersion(gameDir(this))
                    && (RecompImporter.fits("new") || RecompImporter.fits("older"));
        } catch (java.io.IOException e) { return false; }
    }

    /** The big button is always the next step: import, recompile, play; or the job that is running. */
    private void showHome() {
        SharedPreferences p = prefs();
        File dir = gameDir(this);
        boolean ok = GameImporter.installed(dir), have = RecompImporter.installed(userDir(this)), job = RecompileService.running;
        boolean owned = Game.allowed(this);
        boolean first = owned && ok && !have && !job && !busy && canRecompile();
        String jit = Game.jit(p);
        sub.setText("fex".equals(jit) && !RecompImporter.installed(userDir(this)) && RecompileService.available(this) ? R.string.subtitle_setup : subtitle());
        version.setText(getString(R.string.version, BuildConfig.VERSION_NAME));
        skip.setVisibility(first ? View.VISIBLE : View.GONE);
        land.setStill(job || busy);
        go.setOnClickListener(null);
        if (job) {
            go.show(getString(R.string.go_recompiling), RecompileService.percent + "%", RecompileService.percent * 10);
            go.setOnClickListener(v -> askRecompileStop());
        } else if (busy) {
            go.setOnClickListener(v -> askCancel());
        } else if (!owned) {
            go.show(getString(R.string.steam_login), getString(R.string.go_step, 1), -1);
            go.setOnClickListener(v -> askSteamLogin());
        } else if (!ok) {
            go.show(getString(R.string.btn_import_steam), getString(R.string.go_step, 2), -1);
            go.setOnClickListener(v -> askSteamImport());
        } else if (first) {
            go.show(getString(RecompileService.unfinished(this) ? R.string.btn_recomp_resume : R.string.go_recompile), getString(R.string.go_step, 3), -1);
            go.setOnClickListener(v -> askRecompileHere());
        } else {
            go.show(getString(R.string.btn_play), resName() + ", " + p.getInt(PREF_FPS, defaultFps()) + " FPS", -1);
            go.setOnClickListener(v -> startGame());
        }
        state.removeAllViews();
        fact(R.string.fact_files, getString(!ok ? R.string.fact_none : isSdCard(this, dir) ? R.string.status_source_sdcard : R.string.status_source_internal), !ok);
        if (job) {
            fact(R.string.fact_code, getString(R.string.fact_minutes, (System.currentTimeMillis() - RecompileService.startedAt) / 60000), true);
            fact(R.string.fact_screen, getString(R.string.fact_screen_off), false);
        } else {
            boolean todo = !ok || first;
            fact(R.string.fact_code, todo ? getString(ok ? R.string.fact_not_yet : R.string.fact_after) : "recomp".equals(jit) && have ? getString(R.string.val_recompiled)
                    : "cranelift".equals(jit) ? "Cranelift" : "FEX-Emu", todo);
            fact(R.string.cat_saves, saveSetName(saveSet(this)), false);
        }
    }

    private void progress(int of1000) {
        if (busy) go.show(getString(R.string.go_importing), of1000 / 10 + "%", of1000);
    }

    private void askCancel() {
        if (importer == null) return;
        new AlertDialog.Builder(this).setTitle(R.string.cancel_title).setMessage(R.string.cancel_msg)
                .setPositiveButton(R.string.btn_stop, (d, w) -> { if (importer != null) importer.cancel(); })
                .setNegativeButton(R.string.btn_keep_going, null).show();
    }

    private void recompileClicked() { if (RecompileService.running) askRecompileStop(); else askRecompileHere(); }

    private void pickFile(int what) {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        try { startActivityForResult(i, what); } catch (Exception e) { say(getString(R.string.no_picker, e.getMessage())); }
    }

    private File gameSaves() { return new File(userDir(this), "C/Users/Player/AppData/Local/KojimaProductions/DeathStrandingDC"); }

    private void showFolders() {
        File target = bestImportDir(this), obb = getObbDir();
        new AlertDialog.Builder(this).setTitle(R.string.opt_folders).setMessage(getString(R.string.help_text,
                getString(isSdCard(this, target) ? R.string.status_source_sdcard : R.string.status_source_internal),
                GameImporter.freeBytes(target) / 1e9, target.getAbsolutePath(),
                obb != null ? obb.getAbsolutePath() : "Android/obb/ch.plum.dsrecomp",
                gameSaves().getAbsolutePath(), userDir(this).getAbsolutePath())).setPositiveButton(R.string.btn_close, null).show();
    }

    @Override protected void onStart() { super.onStart(); if (land != null) land.setOn(true); }
    @Override protected void onStop() { super.onStop(); if (land != null) land.setOn(false); }

    @Override protected void onResume() {
        super.onResume();
        if (login != null) login.setFront(true);
        if (land == null) return;
        if (importer == null && !busy) refresh();
        showOptions();
        ui.removeCallbacks(recompileTick);
        if (RecompileService.running || RecompileService.result != null) recompileTick.run();
    }

    @Override protected void onPause() {
        super.onPause();
        if (login != null) login.setFront(false);
        ui.removeCallbacks(recompileTick);
    }

    /** Shows how the recompile job (RecompileService) is doing while this screen is open. */
    private final Runnable recompileTick = new Runnable() {
        @Override public void run() {
            String end = RecompileService.result;
            if (RecompileService.running || end == null) {
                showHome();
                if (cat == 4) showOptions();
                ui.postDelayed(this, 1000);
                return;
            }
            RecompileService.result = null;
            showHome();
            showOptions();
            say(end.isEmpty() ? getString(R.string.recomp_here_done) : getString(R.string.recomp_here_failed, end));
        }
    };

    private void askRecompileHere() {
        if (!GameImporter.installed(gameDir(this))) { say(R.string.recomp_no_game); return; }
        if (RecompileService.gameRunning(this)) { say(R.string.recomp_close_game); return; }
        new AlertDialog.Builder(this)
                .setTitle(R.string.btn_recomp_here)
                .setMessage(RecompileService.unfinished(this) ? R.string.recomp_here_resume : R.string.recomp_here_msg)
                .setPositiveButton(R.string.btn_start, (d, w) -> {
                    startForegroundService(new Intent(this, RecompileService.class));
                    RecompileService.result = null;
                    RecompileService.percent = 0;
                    RecompileService.startedAt = System.currentTimeMillis();
                    say("");
                    ui.removeCallbacks(recompileTick);
                    recompileTick.run();
                })
                .setNegativeButton(R.string.btn_cancel, null)
                .show();
    }

    private void askRecompileStop() {
        new AlertDialog.Builder(this)
                .setTitle(R.string.btn_recomp_stop)
                .setMessage(R.string.recomp_stop_msg)
                .setPositiveButton(R.string.btn_stop, (d, w) -> startService(new Intent(this, RecompileService.class).setAction(RecompileService.STOP)))
                .setNegativeButton(R.string.btn_keep_going, null)
                .show();
    }

    private void refresh() {
        File found = gameDir(this);
        boolean ok = GameImporter.installed(found);
        List<File> packSearch = new ArrayList<>(allObbDirs(this));
        packSearch.add(GameImporter.HUB_FALLBACK);
        File pack = ok ? null : GameImporter.findPack(packSearch);
        if (pack != null && importer == null) { unpack(pack, pack::delete); return; }
        say(ok || !Game.allowed(this) ? "" : getString(R.string.status_no_data));
        showHome();
    }

    private void setBusy(boolean busy) {
        this.busy = busy;
        /* 75 GB takes a while: the screen going off would pause the copy */
        if (busy) getWindow().addFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else getWindow().clearFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (busy) progress(0);
        showHome();
        showOptions();
    }

    private void unpack(File pack, Runnable afterwards) {
        setBusy(true);
        File dest = importDest();
        importer = new GameImporter(this, dest, (file, done, total, bps) -> ui.post(() -> {
            progress(total > 0 ? (int) (done * 1000 / total) : 0);
            String rate = bps > 0 ? String.format(Locale.ROOT, " (%.0f MB/s)", bps / 1e6) : "";
            say(getString(R.string.progress_extracting, file, done / 1e9, total / 1e9, rate));
        }));
        final GameImporter imp = importer;
        final android.os.ParcelFileDescriptor pfd = packFd;
        new Thread(() -> {
            GameImporter.Result r;
            if (pfd != null) {
                try (java.io.FileInputStream fis = new java.io.FileInputStream(pfd.getFileDescriptor())) {
                    r = imp.extractPack(fis.getChannel(), afterwards);
                } catch (Exception e) {
                    r = new GameImporter.Result(false, getString(R.string.imp_extract_failed, String.valueOf(e.getMessage())));
                }
            } else {
                r = imp.extractPack(pack, afterwards);
            }
            final GameImporter.Result res = r;
            ui.post(() -> {
                importer = null;
                if (packFd != null) { try { packFd.close(); } catch (Exception ignored) { } packFd = null; }
                setBusy(false);
                refresh();
                boolean ok = GameImporter.installed(gameDir(this));
                say(ok ? getString(R.string.status_ready_to_play, res.message) : res.message);
            });
        }, "unpack").start();
    }

    private SteamLogin login;

    /** Shows a QR code that the player approves in the Steam app; Steam then says whether they own the game. */
    private void askSteamLogin() {
        if (login != null) return;
        LinearLayout box = box(LinearLayout.HORIZONTAL);
        box.setPadding(px(24), px(16), px(24), 0);
        box.setGravity(Gravity.CENTER_VERTICAL);
        ImageView qr = new ImageView(this);
        qr.setBackgroundColor(Color.WHITE);
        qr.setKeepScreenOn(true);
        qr.setContentDescription(getString(R.string.steam_qr));
        box.addView(qr, new LinearLayout.LayoutParams(px(210), px(210)));
        TextView how = text(getString(R.string.steam_wait_code), 14, INK, "sans-serif");
        how.setLineSpacing(px(3), 1);
        how.setPadding(px(22), 0, 0, 0);
        box.addView(how, new LinearLayout.LayoutParams(0, -2, 1));
        String[] link = { null };
        AlertDialog d = new AlertDialog.Builder(this).setTitle(R.string.steam_login).setView(box)
                .setNegativeButton(R.string.btn_cancel, null).setNeutralButton(R.string.steam_open_app, null).create();
        login = new SteamLogin(this, new SteamLogin.Listener() {
            @Override public void code(String url) {
                link[0] = url;
                qr.setImageDrawable(qrPicture(url));
                how.setText(R.string.steam_how);
            }
            @Override public void approved() { how.setText(R.string.steam_checking); }
            @Override public void done(boolean owned) {
                d.dismiss();
                if (owned) usePcSaves();
                say(owned ? R.string.steam_ok : R.string.steam_not_owned);
                showHome();
                showOptions();
            }
            @Override public void failed(String why) { d.dismiss(); say(why); }
        });
        d.setOnDismissListener(x -> { if (login != null) login.stop(); login = null; });
        d.setCanceledOnTouchOutside(false);
        d.show();
        // for a player whose Steam app is on this same device
        d.getButton(AlertDialog.BUTTON_NEUTRAL).setOnClickListener(v -> {
            if (link[0] == null) return;
            try { startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(link[0]))); } catch (Exception e) { say(R.string.steam_no_app); }
        });
        login.start();
    }

    private Drawable qrPicture(String s) {
        boolean[][] m = QrCode.make(s);
        int n = m.length + 8;
        Bitmap b = Bitmap.createBitmap(n, n, Bitmap.Config.ARGB_8888);
        b.eraseColor(Color.WHITE);
        for (int y = 0; y < m.length; y++) for (int x = 0; x < m.length; x++) if (m[y][x]) b.setPixel(x + 4, y + 4, Color.BLACK);
        android.graphics.drawable.BitmapDrawable d = new android.graphics.drawable.BitmapDrawable(getResources(), b);
        d.setFilterBitmap(false);
        return d;
    }

    /** Saves copied from the PC sit in a folder named after the account: use them, unless the player has picked before. */
    private void usePcSaves() {
        String id = prefs().getString(SteamLogin.PREF_OWNER, "");
        if (!prefs().contains(PREF_SAVES) && saveSets(this).contains(id)) put(PREF_SAVES, id);
    }

    @Override protected void onDestroy() {
        if (login != null) login.stop();
        super.onDestroy();
    }

    private void startGame() {
        if (!Game.allowed(this)) { askSteamLogin(); return; }
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        Intent i = new Intent(this, WdActivity.class);
        i.putExtra("game_dir", gameDir(this).getAbsolutePath());
        i.putExtra("user_dir", userDir(this).getAbsolutePath());
        i.putExtra("save_dir", saveDir(this).getAbsolutePath());
        i.putExtra("res_mode", p.getString(PREF_RES, defaultRes()));
        i.putExtra("gfx_preset", p.getString(PREF_PRESET, defaultPreset()));
        i.putExtra("fps_cap", p.getInt(PREF_FPS, defaultFps()));
        i.putExtra("touch_mode", p.getString(PREF_TOUCH, "auto"));
        VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
        if (cd != null) {
            i.putExtra("vk_driver", "custom");
            i.putExtra("vk_dir", cd.dirPath);
            i.putExtra("vk_lib", cd.libName);
            i.putExtra("vk_name", cd.name);
        } else {
            i.putExtra("vk_driver", p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"));
        }
        startActivity(i);
    }

    private void pickPack() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        i.putExtra(Intent.EXTRA_MIME_TYPES, new String[] { "application/zip", "application/x-zip-compressed", "application/octet-stream" });
        startActivityForResult(i, PICK_PACK);
    }

    /** Where an import goes: over the installed copy if there is one, else the volume with the most free space. */
    private File importDest() {
        File have = gameDir(this);
        return GameImporter.installed(have) ? have : bestImportDir(this);
    }

    private void askSteamImport() {
        File dest = importDest();
        String where = getString(isSdCard(this, dest) ? R.string.status_source_sdcard : R.string.status_source_internal);
        String msg = GameImporter.installed(dest)
                ? getString(R.string.steam_import_again, where)
                : getString(R.string.steam_import_msg, where, GameImporter.freeBytes(dest) / 1e9);
        new AlertDialog.Builder(this)
                .setTitle(R.string.btn_import_steam)
                .setMessage(msg)
                .setPositiveButton(R.string.btn_import_folder, (d, w) -> pickFolder())
                .setNeutralButton(R.string.btn_how_to, (d, w) -> showInstructions())
                .setNegativeButton(R.string.btn_cancel, null)
                .show();
    }

    private void askRecompImport() {
        new AlertDialog.Builder(this)
                .setTitle(R.string.btn_recomp)
                .setMessage(R.string.recomp_msg)
                .setPositiveButton(R.string.btn_choose_file, (d, w) -> {
                    pickFile(PICK_RECOMP);
                })
                .setNegativeButton(R.string.btn_cancel, null)
                .show();
    }

    private void importRecomp(Uri uri) {
        setBusy(true);
        say(getString(R.string.recomp_busy, 0));
        new Thread(() -> {
            String error = null;
            try {
                int[] last = { 0 };
                RecompImporter.install(getContentResolver(), uri, userDir(this), gameDir(this), pc -> {
                    if (pc == last[0]) return;
                    last[0] = pc;
                    ui.post(() -> { progress(pc * 10); say(getString(R.string.recomp_busy, pc)); });
                });
                getSharedPreferences(PREFS, MODE_PRIVATE).edit().putString(PREF_JIT, "recomp").apply();
            } catch (Exception e) { error = String.valueOf(e.getMessage()); }
            final String err = error;
            ui.post(() -> {
                setBusy(false);
                showOptions();
                say(err == null ? getString(R.string.recomp_done) : getString(R.string.recomp_failed, err));
            });
        }, "recomp-import").start();
    }

    private void showInstructions() {
        new AlertDialog.Builder(this)
                .setTitle(R.string.how_title)
                .setMessage(getString(R.string.how_text, importDest().getAbsolutePath(),
                        gameSaves().getAbsolutePath()))
                .setPositiveButton(R.string.btn_close, null)
                .show();
    }

    private void pickFolder() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        startActivityForResult(i, PICK_FOLDER);
    }

    @Override protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req == EXPORT_LOG && res == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            new Thread(() -> {
                try {
                    byte[] payload = buildExportLog().getBytes(StandardCharsets.UTF_8);
                    try (java.io.OutputStream os = getContentResolver().openOutputStream(uri, "wt")) {
                        if (os == null) throw new java.io.IOException("openOutputStream returned null");
                        os.write(payload);
                        os.flush();
                    }
                    int kb = Math.max(1, (payload.length + 1023) / 1024);
                    ui.post(() -> say(getString(R.string.status_log_exported, kb)));
                } catch (Exception e) {
                    ui.post(() -> say(getString(R.string.status_log_export_failed, String.valueOf(e.getMessage()))));
                }
            }, "log-export").start();
            return;
        }
        if (req == PICK_RECOMP && res == RESULT_OK && data != null && data.getData() != null) {
            importRecomp(data.getData());
            return;
        }
        if (req == PICK_LSFG && res == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            say("Copying Lossless.dll...");
            new Thread(() -> {
                File dst = lsfgDll(this), tmp = new File(dst.getPath() + ".tmp");
                String msg;
                try {
                    dst.getParentFile().mkdirs();
                    try (java.io.InputStream in = getContentResolver().openInputStream(uri);
                         java.io.OutputStream out = new java.io.FileOutputStream(tmp)) {
                        if (in == null) throw new java.io.IOException("the file cannot be opened");
                        byte[] buf = new byte[1 << 16];
                        int n;
                        while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
                    }
                    byte[] head = new byte[2];
                    try (FileInputStream f = new FileInputStream(tmp)) { f.read(head); }
                    if (tmp.length() < 64 * 1024 || head[0] != 'M' || head[1] != 'Z')
                        throw new java.io.IOException("this is not Lossless.dll (no MZ header, or too small)");
                    dst.delete();
                    if (!tmp.renameTo(dst)) throw new java.io.IOException("could not save it");
                    msg = String.format(Locale.US, "Lossless.dll installed (%.1f MB)", dst.length() / 1048576.0);
                } catch (Exception e) {
                    tmp.delete();
                    msg = "Lossless.dll: " + e.getMessage();
                }
                final String m = msg;
                ui.post(() -> { showOptions(); say(m); });
            }, "lsfg-import").start();
            return;
        }
        if (req == PICK_DRIVER && res == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            new Thread(() -> {
                try {
                    VulkanDriverManager.CustomDriver drv = VulkanDriverManager.importUri(this, uri);
                    getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                            .putString(VulkanDriverManager.PREF_DRIVER_MODE, "custom:" + drv.id).apply();
                    ui.post(() -> {
                        showOptions();
                        say(getString(R.string.drv_imported, drv.name));
                    });
                } catch (Exception e) {
                    ui.post(() -> say(getString(R.string.drv_import_failed, String.valueOf(e.getMessage()))));
                }
            }, "drv-import").start();
            return;
        }
        if (req == PICK_PACK && res == RESULT_OK && data != null && data.getData() != null) {
            Uri doc = data.getData();
            try {
                packFd = getContentResolver().openFileDescriptor(doc, "r");
                if (packFd == null) { say(R.string.status_pack_unreadable); return; }
                unpack(null, () -> {
                    try { android.provider.DocumentsContract.deleteDocument(getContentResolver(), doc); } catch (Exception ignored) { }
                });
            } catch (Exception e) {
                say(getString(R.string.status_pack_unreadable_err, String.valueOf(e.getMessage())));
            }
            return;
        }
        if (req != PICK_FOLDER || res != RESULT_OK || data == null || data.getData() == null) return;
        Uri tree = data.getData();
        setBusy(true);
        File dest = importDest();
        importer = new GameImporter(this, dest, (file, done, total, bps) -> ui.post(() -> {
            progress(total > 0 ? (int) (done * 1000 / total) : 0);
            String rate = bps > 0 ? String.format(Locale.ROOT, " (%.0f MB/s)", bps / 1e6) : "";
            say(getString(R.string.progress_copying, file, done / 1e9, total / 1e9, rate));
        }));
        new Thread(() -> {
            GameImporter.Result r = importer.importTree(tree);
            ui.post(() -> {
                importer = null;
                setBusy(false);
                refresh();
                if (!r.ok || !GameImporter.installed(gameDir(this))) say(r.message);
                else if (GameImporter.testedVersion(gameDir(this))) say(getString(R.string.status_ready_to_play, r.message));
                else say(r.message + " " + getString(R.string.status_other_version));
            });
        }, "import").start();
    }
}
