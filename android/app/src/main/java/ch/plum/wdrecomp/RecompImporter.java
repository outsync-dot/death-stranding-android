package ch.plum.wdrecomp;

import android.content.ContentResolver;
import android.net.Uri;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.MessageDigest;
import java.util.HashSet;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import org.json.JSONObject;

/** Installs ds-recompiled.zip, the game code Recompile.bat makes on the player's PC from their own copy. */
final class RecompImporter {
    static final int FORMAT = 2;    // docker/recompile/recompile.py
    /** ds.exe of Steam build 13300582, the only version the recompiler was made for. */
    static final String EXE_SHA256 = "9d5306d7eb2f5d3135c63accc3e74b8f9b029f9d76112a6aae4a38fdbb4edd2b";
    static final String[] LIBS = Game.E33 ? new String[] { "librecomp.so", "recomp_libogg_64.so", "recomp_libvorbis_64.so",
            "recomp_OpenColorIO_2_3.so", "recomp_amd_fidelityfx_upscaler_dx12.so", "recomp_amd_fidelityfx_framegeneration_dx12.so" }
            : new String[] { "librecomp.so", "recomp_oo2core_7_win64.so", "recomp_bink2w64.so",
            "recomp_dxcompiler.so", "recomp_dxil.so" };
    /** What the two kinds of code need from the processor, as /proc/cpuinfo names it. */
    private static final String[] NEW = { "i8mm", "bf16" }, OLDER = { "lrcpc", "atomics", "asimdhp", "asimddp" };

    interface Progress { void update(int percent); }

    static boolean installed(File userDir) { return new File(userDir, "recomp/" + LIBS[0]).isFile(); }

    static void install(ContentResolver cr, Uri zip, File userDir, File gameDir, Progress progress) throws Exception {
        File dir = new File(userDir, "recomp"), part = new File(userDir, "recomp.part");
        clear(part);
        if (!part.mkdirs()) throw new IOException("cannot write to the app's folder");
        try (InputStream in = cr.openInputStream(zip)) {
            if (in == null) throw new IOException("the file cannot be opened");
            ZipInputStream z = new ZipInputStream(in);
            ZipEntry e = z.getNextEntry();
            if (e == null || !"recompiled.json".equals(e.getName())) throw new IOException("this is not a ds-recompiled.zip");
            ByteArrayOutputStream text = new ByteArrayOutputStream();
            byte[] buf = new byte[1 << 20];
            int n;
            while ((n = z.read(buf)) > 0) {
                text.write(buf, 0, n);
                if (text.size() > 1 << 16) throw new IOException("this is not a ds-recompiled.zip");
            }
            JSONObject info = new JSONObject(new String(text.toByteArray(), StandardCharsets.UTF_8));
            if (info.getInt("format") != FORMAT) throw new IOException("made for another version of this app; run Recompile.bat from the same version");
            checkProcessor(info.getString("device"));
            progress.update(1);
            File exe = GameImporter.exe(gameDir);
            if (exe != null && exe.isFile() && !sha256(exe).equals(info.getString("exe_sha256")))
                throw new IOException("made from a different version of the game than the one on this device");
            JSONObject files = info.getJSONObject("files");
            long total = 0, done = 0;
            for (String lib : LIBS) total += files.getJSONObject(lib).getLong("size");
            // here, and once more in the app's private folder at the next start
            if (userDir.getUsableSpace() < 2 * total + (64L << 20))
                throw new IOException("not enough free space, " + ((2 * total >> 20) + 64) + " MB are needed");
            Set<String> missing = new HashSet<>(java.util.Arrays.asList(LIBS));
            while ((e = z.getNextEntry()) != null) {
                if (!missing.remove(e.getName())) throw new IOException("unexpected file in it: " + e.getName());
                JSONObject want = files.getJSONObject(e.getName());
                long left = want.getLong("size");
                MessageDigest md = MessageDigest.getInstance("SHA-256");
                try (OutputStream out = new FileOutputStream(new File(part, e.getName()))) {
                    while ((n = z.read(buf)) > 0) {
                        if ((left -= n) < 0) break;
                        out.write(buf, 0, n);
                        md.update(buf, 0, n);
                        done += n;
                        progress.update((int) (1 + 99 * done / Math.max(1, total)));
                    }
                }
                if (left != 0 || !hex(md).equals(want.getString("sha256"))) throw new IOException("the file is damaged, copy it again");
            }
            if (!missing.isEmpty()) throw new IOException("incomplete, missing " + missing);
            dir.mkdirs();
            for (String lib : LIBS)
                Files.move(new File(part, lib).toPath(), new File(dir, lib).toPath(), java.nio.file.StandardCopyOption.REPLACE_EXISTING);
        } finally {
            clear(part);
        }
    }

    private static void checkProcessor(String device) throws IOException {
        if (!fits(device)) throw new IOException("older".equals(device) ? "this device's processor is too old for it"
                : "made for a newer processor; run Recompile.bat again and type 2 for an older one");
    }

    /** Whether this device can run code made for "new" or "older" processors. */
    static boolean fits(String device) throws IOException {
        String has = null;
        for (String line : new String(Files.readAllBytes(new File("/proc/cpuinfo").toPath()), StandardCharsets.UTF_8).split("\n"))
            if (line.startsWith("Features")) { has = line + " "; break; }
        if (has == null) return true;
        for (String f : "older".equals(device) ? OLDER : NEW) if (!has.contains(" " + f + " ")) return false;
        return true;
    }

    private static void clear(File dir) {
        File[] old = dir.listFiles();
        if (old != null) for (File f : old) f.delete();
        dir.delete();
    }

    static String sha256(File f) throws Exception {
        MessageDigest md = MessageDigest.getInstance("SHA-256");
        byte[] buf = new byte[1 << 20];
        try (InputStream in = new FileInputStream(f)) { int n; while ((n = in.read(buf)) > 0) md.update(buf, 0, n); }
        return hex(md);
    }

    private static String hex(MessageDigest md) {
        StringBuilder s = new StringBuilder();
        for (byte b : md.digest()) s.append(String.format(java.util.Locale.US, "%02x", b));
        return s.toString();
    }
}
