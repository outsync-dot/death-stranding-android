package ch.plum.wdrecomp;

import android.app.ActivityManager;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.os.IBinder;
import android.os.PowerManager;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Recompiles the player's own copy of the game on this device: llvm_aot (jit/src/bin) turns the game's code into LLVM IR
 * and dsllc (jit/dsllc) compiles and links it. Both are programs in the app's library folder, the only place Android
 * lets an app run programs from. Finished pieces stay in files/recompile, so a stopped job goes on where it was.
 */
public final class RecompileService extends Service {
    static final String STOP = "stop";
    private static final long MB = 1 << 20;
    /** file, load address (runtime/src/modules_lazy.c), pieces, library, share of the work in percent */
    private static final String[][] PARTS = {
            { "oo2core_7_win64.dll", "0x180000000", "40", "recomp_oo2core_7_win64.so", "1" },
            { "bink2w64.dll", "0x181000000", "40", "recomp_bink2w64.so", "1" },
            { "dxil.dll", "0x184000000", "60", "recomp_dxil.so", "2" },
            { "dxcompiler.dll", "0x182000000", "400", "recomp_dxcompiler.so", "16" },
            { "ds.exe", "0x140000000", "1500", "librecomp.so", "80" } };
    private static final Pattern PROGRESS = Pattern.compile("\\[llvm-aot\\] progress (\\d+)/(\\d+)");

    /* read by the launcher, which is in the same process */
    static volatile boolean running;
    static volatile int percent;
    static volatile String result;      // null while running; "" = finished; otherwise what went wrong
    static volatile long startedAt;

    private volatile boolean stopped;
    private volatile Process child;
    private PowerManager.WakeLock wake;

    static File workDir(Context c) { return new File(c.getFilesDir(), "recompile"); }
    static boolean unfinished(Context c) { return new File(workDir(c), "key").isFile(); }
    static boolean available(Context c) { return tool(c, "libllvm_aot.so").canExecute() && tool(c, "libdsllc.so").canExecute(); }
    private static File tool(Context c, String name) { return new File(c.getApplicationInfo().nativeLibraryDir, name); }

    static boolean gameRunning(Context c) {
        List<ActivityManager.RunningAppProcessInfo> all = c.getSystemService(ActivityManager.class).getRunningAppProcesses();
        if (all != null) for (ActivityManager.RunningAppProcessInfo p : all) if (p.processName.endsWith(":game")) return true;
        return false;
    }

    @Override public IBinder onBind(Intent i) { return null; }

    @Override public int onStartCommand(Intent i, int flags, int id) {
        if (i != null && STOP.equals(i.getAction())) {
            stopped = true;
            Process p = child;
            if (p != null) p.destroyForcibly();     // the compilers it started end with it
            if (!running) stopSelf();
            return START_NOT_STICKY;
        }
        if (running) return START_NOT_STICKY;
        running = true; result = null; percent = 0; startedAt = System.currentTimeMillis();
        getSystemService(NotificationManager.class).createNotificationChannel(
                new NotificationChannel("recompile", getString(R.string.btn_recomp_here), NotificationManager.IMPORTANCE_LOW));
        startForeground(1, note());
        wake = getSystemService(PowerManager.class).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "dsrecomp:recompile");
        wake.acquire(6 * 3600_000L);
        new Thread(() -> {
            String error = "";
            try { work(); }
            catch (Throwable e) { error = stopped ? getString(R.string.recomp_stopped) : String.valueOf(e.getMessage()); }
            finish(error);
        }, "recompile").start();
        return START_NOT_STICKY;
    }

    private void finish(String error) {
        result = error;
        running = false;
        if (wake.isHeld()) wake.release();
        stopForeground(STOP_FOREGROUND_REMOVE);
        if (!stopped) getSystemService(NotificationManager.class).notify(2, base()
                .setContentText(error.isEmpty() ? getString(R.string.recomp_done) : getString(R.string.recomp_here_failed, error)).setAutoCancel(true).build());
        stopSelf();
    }

    private Notification.Builder base() {
        PendingIntent open = PendingIntent.getActivity(this, 0, new Intent(this, Launcher.class), PendingIntent.FLAG_IMMUTABLE);
        return new Notification.Builder(this, "recompile").setSmallIcon(android.R.drawable.stat_sys_download_done)
                .setContentTitle("Death Stranding").setContentIntent(open);
    }

    private Notification note() {
        PendingIntent stop = PendingIntent.getService(this, 1, new Intent(this, RecompileService.class).setAction(STOP), PendingIntent.FLAG_IMMUTABLE);
        return base().setContentText(getString(R.string.recomp_here_busy, percent)).setProgress(100, percent, false).setOngoing(true)
                .setOnlyAlertOnce(true).addAction(new Notification.Action.Builder(null, getString(R.string.btn_stop), stop).build()).build();
    }

    private void progress(int pc) {
        if (pc == percent) return;
        percent = pc;
        getSystemService(NotificationManager.class).notify(1, note());
    }

    private void work() throws Exception {
        File game = Launcher.gameDir(this), exe = GameImporter.findChildCI(game, "ds.exe");
        if (exe == null) throw new IOException(getString(R.string.recomp_no_game));
        String sha = RecompImporter.sha256(exe);
        if (!RecompImporter.EXE_SHA256.equals(sha)) throw new IOException(getString(R.string.recomp_wrong_game));
        String device = RecompImporter.fits("new") ? "new" : RecompImporter.fits("older") ? "older" : null;
        if (device == null) throw new IOException(getString(R.string.recomp_old_cpu));

        // pieces of an earlier try count only if everything about them is the same
        File dir = workDir(this), key = new File(dir, "key");
        String want = RecompImporter.FORMAT + " " + sha + " " + device + " " + BuildConfig.VERSION_CODE;
        if (!key.isFile() || !want.equals(new String(Files.readAllBytes(key.toPath()), StandardCharsets.UTF_8))) {
            delete(dir);
            if (!dir.mkdirs()) throw new IOException("cannot write to the app's folder");
            if (dir.getUsableSpace() < 3000 * MB) { delete(dir); throw new IOException(getString(R.string.recomp_space, 3000)); }
            Files.write(key.toPath(), want.getBytes(StandardCharsets.UTF_8));
        }
        int base = 0;
        for (String[] p : PARTS) {
            int share = Integer.parseInt(p[4]);
            if (!new File(dir, p[3]).isFile()) build(dir, GameImporter.findChildCI(game, p[0]), p, device, base, share);
            base += share;
            progress(Math.min(99, base));
        }
        install(dir);
        getSharedPreferences(Launcher.PREFS, MODE_PRIVATE).edit().putString(Launcher.PREF_JIT, "recomp").commit();
        delete(dir);
        progress(100);
    }

    /** About 1 GB for each compiler and 1 GB left over. */
    private int jobs() {
        ActivityManager.MemoryInfo m = new ActivityManager.MemoryInfo();
        getSystemService(ActivityManager.class).getMemoryInfo(m);
        long avail = m.availMem;
        // availMem leaves out what the kernel can take back, such as gigabytes of the GPU's page pool after the game has run
        try {
            for (String l : Files.readAllLines(new File("/proc/meminfo").toPath()))
                if (l.startsWith("MemAvailable:")) avail = Math.max(avail, Long.parseLong(l.replaceAll("[^0-9]", "")) * 1024);
        } catch (IOException | RuntimeException e) { /* keep Android's number */ }
        return (int) Math.max(1, Math.min(Math.min(4, Runtime.getRuntime().availableProcessors() - 1), (avail - 700 * MB) / (1000 * MB)));
    }

    private void build(File dir, File src, String[] p, String device, int base, int share) throws Exception {
        if (src == null) throw new IOException(p[0] + " is missing");
        File out = new File(dir, "o_" + p[3]);
        out.mkdirs();
        int jobs = jobs();
        String last = "";
        for (int attempt = 0; ; attempt++) {
            for (File f : list(out)) if (f.getName().endsWith(".ll") || f.getName().endsWith(".tmp")) f.delete();
            int[] rc = { 0 };
            String[] err = { "" };
            rc[0] = run(line -> {
                Matcher m = PROGRESS.matcher(line);
                if (m.find()) progress(base + (int) (share * Long.parseLong(m.group(1)) / Math.max(1, Long.parseLong(m.group(2)))));
                else if (line.contains("failed")) err[0] = line;
            }, tool(this, "libllvm_aot.so").getPath(), src.getPath(), out.getPath(), "--base", p[1], "--native", "--tso", "1",
                    "--shards", p[2], "--jobs", String.valueOf(jobs), "--resume", "--giant", "100",
                    "--cc", tool(this, "libdsllc.so").getPath() + " --device=" + device);
            boolean left = false;
            for (File f : list(out)) if (f.getName().endsWith(".ll")) left = true;
            if (rc[0] == 0 && !left && new File(out, "table.o").isFile() && new File(out, "fallback.o").isFile()) break;
            last = err[0].isEmpty() ? "code " + rc[0] : err[0];
            if (stopped || attempt == 3) throw new IOException(p[0] + ": " + last);
            jobs = Math.max(1, jobs / 2);       // usually too little memory; finished pieces are kept
        }
        StringBuilder objs = new StringBuilder(out + "/table.o\n" + out + "/fallback.o\n");
        for (String kind : new String[] { "shard_", "big_" })
            for (File f : list(out)) if (f.getName().startsWith(kind) && f.getName().endsWith(".o")) objs.append(f).append('\n');
        File rsp = new File(out, "objects"), so = new File(dir, p[3] + ".part");
        Files.write(rsp.toPath(), objs.toString().getBytes(StandardCharsets.UTF_8));
        StringBuilder err = new StringBuilder();
        List<String> cmd = new ArrayList<>(Arrays.asList(tool(this, "libdsllc.so").getPath(), "--link", "-EL", "--fix-cortex-a53-843419",
                "--eh-frame-hdr", "-m", "aarch64linux", "-shared", "-z", "max-page-size=16384", "-z", "defs", "-z", "now", "-z", "relro",
                "--hash-style=gnu", "-o", so.getPath(), "@" + rsp));
        for (String l : new String[] { "m", "c", "dl" }) cmd.add(tool(this, "libstub_" + l + ".so").getPath());
        if (run(line -> { if (err.length() < 300) err.append(line).append(' '); }, cmd.toArray(new String[0])) != 0)
            throw new IOException(p[0] + ": " + err);
        if (!so.renameTo(new File(dir, p[3]))) throw new IOException("cannot save " + p[3]);
        delete(out);
    }

    /** The old code stays until all of the new code is there. */
    private void install(File dir) throws IOException {
        File to = new File(Launcher.userDir(this), "recomp"), part = new File(Launcher.userDir(this), "recomp.part");
        delete(part);
        if (!part.mkdirs()) throw new IOException("cannot write to the app's folder");
        try {
            for (String lib : RecompImporter.LIBS) Files.copy(new File(dir, lib).toPath(), new File(part, lib).toPath());
            to.mkdirs();
            for (String lib : RecompImporter.LIBS)
                Files.move(new File(part, lib).toPath(), new File(to, lib).toPath(), StandardCopyOption.REPLACE_EXISTING);
        } finally { delete(part); }
    }

    private interface Line { void got(String s); }

    private int run(Line to, String... cmd) throws Exception {
        if (stopped) throw new IOException("stopped");
        Process p = new ProcessBuilder(cmd).redirectErrorStream(true).start();
        child = p;
        if (stopped) p.destroyForcibly();
        try (BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8));
             FileOutputStream log = new FileOutputStream(new File(Launcher.userDir(this), "recompile.log"), true)) {
            String s;
            while ((s = r.readLine()) != null) {
                to.got(s);
                if (!s.contains("] progress")) log.write((s.substring(0, Math.min(400, s.length())) + "\n").getBytes(StandardCharsets.UTF_8));
            }
        }
        int rc = p.waitFor();
        child = null;
        if (stopped) throw new IOException("stopped");
        return rc;
    }

    private static File[] list(File dir) {
        File[] f = dir.listFiles();
        if (f == null) return new File[0];
        Arrays.sort(f);
        return f;
    }

    static void delete(File f) {
        for (File x : list(f)) delete(x);
        f.delete();
    }
}
