package ch.plum.wdrecomp;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.os.IBinder;

/**
 * Runs in the game's process for as long as the game is open. Without it Android counts the game as a leftover the moment
 * the player looks at another app, and closes it first when memory is short. With it the game keeps the rank of an app in use.
 */
public final class KeepOpen extends Service {
    @Override public IBinder onBind(Intent i) { return null; }

    @Override public int onStartCommand(Intent i, int flags, int id) {
        getSystemService(NotificationManager.class).createNotificationChannel(
                new NotificationChannel("open", getString(R.string.keep_open_channel), NotificationManager.IMPORTANCE_LOW));
        PendingIntent back = PendingIntent.getActivity(this, 0,
                new Intent(this, WdActivity.class).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP), PendingIntent.FLAG_IMMUTABLE);
        startForeground(3, new Notification.Builder(this, "open").setSmallIcon(android.R.drawable.ic_media_play)
                .setContentTitle(getApplicationInfo().loadLabel(getPackageManager())).setContentText(getString(R.string.keep_open_text))
                .setContentIntent(back).setOngoing(true).build());
        return START_NOT_STICKY;
    }
}
