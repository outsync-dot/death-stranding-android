package ch.plum.wdrecomp;

import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.os.IBinder;
import android.system.Os;

import java.io.File;

/**
 * "Check graphics driver" in the launcher: loads the selected Vulkan driver the way the game does and lets
 * gfx/hp_drvcheck.c write driver_report.txt. In a process of its own, because a driver may crash or hang, and
 * because the driver of a process cannot be changed once it is loaded. Needs no game files.
 */
public final class DriverCheck extends Service {
    private static native void nativeRun(String userDir, String tmpDir);

    static File report(Context c) { return new File(Launcher.userDir(c), "driver_report.txt"); }

    @Override public IBinder onBind(Intent i) { return null; }

    @Override public int onStartCommand(Intent in, int flags, int id) {
        new Thread(null, () -> {
            try {
                SharedPreferences p = getSharedPreferences(Launcher.PREFS, MODE_PRIVATE);
                VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
                if (cd != null) {
                    Os.setenv("WD_VK_DRIVER", "custom", true);
                    Os.setenv("WD_VK_DRIVER_DIR", cd.dirPath, true);
                    Os.setenv("WD_VK_DRIVER_LIB", cd.libName, true);
                    Os.setenv("WD_VK_DRIVER_NAME", cd.name, true);
                } else Os.setenv("WD_VK_DRIVER", p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"), true);
                File tmp = new File(getCacheDir(), "adrenotools-check");
                tmp.mkdirs();
                System.loadLibrary("SDL3");
                System.loadLibrary("main");
                nativeRun(Launcher.userDir(this).getAbsolutePath(), tmp.getAbsolutePath());
            } catch (Throwable t) {
                android.util.Log.e("WDRecomp", "driver check", t);
            }
            stopSelf();
            Runtime.getRuntime().halt(0);
        }, "driver-check", 8 << 20).start();
        return START_NOT_STICKY;
    }
}
