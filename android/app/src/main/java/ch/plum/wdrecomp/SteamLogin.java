package ch.plum.wdrecomp;

import android.content.Context;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Base64;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.net.URLEncoder;
import java.nio.charset.StandardCharsets;

/**
 * Asks Steam whether the player owns the game. They approve a QR code in their own Steam app, so this app never sees a
 * password. Steam's answer (account number, owned or not) is all that is kept; the sign-in itself is used once, stays in
 * memory and is ended afterwards.
 */
final class SteamLogin {
    /** Death Stranding Director's Cut. */
    static final int APP = 1850570;
    static final String PREF_OWNER = "steam_owner";    // account number that owns the game; absent = not checked
    private static final String HOST = "https://api.steampowered.com/", AUTH = "IAuthenticationService/";
    private static final long GIVE_UP_MS = 10 * 60 * 1000;

    interface Listener {
        void code(String url);
        void approved();
        void done(boolean owned);
        /** No connection, or Steam gave an answer we do not understand. */
        void failed(String why);
    }

    static boolean owned(Context c) { return c.getSharedPreferences(Launcher.PREFS, Context.MODE_PRIVATE).contains(PREF_OWNER); }

    private final Context app;
    private final Listener to;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private volatile boolean stopped;
    /** Android cuts a background app off the network, and the player is in the Steam app to approve the code. */
    private volatile boolean front = true;
    private final Object wake = new Object();
    private int result;

    SteamLogin(Context c, Listener l) { app = c.getApplicationContext(); to = l; }

    void start() { new Thread(this::run, "steam-login").start(); }
    void stop() { stopped = true; synchronized (wake) { wake.notifyAll(); } }

    /** The launcher came to the front (asks Steam at once) or left it. */
    void setFront(boolean on) { front = on; if (on) synchronized (wake) { wake.notifyAll(); } }

    private void pause(long ms) {
        synchronized (wake) { try { if (!stopped) wake.wait(ms); } catch (InterruptedException e) { stopped = true; } }
    }

    private void tell(Runnable r) { ui.post(() -> { if (!stopped) r.run(); }); }

    private void run() {
        try {
            JSONObject t = waitForApproval();
            if (t == null) return;
            tell(to::approved);
            String refresh = t.optString("refresh_token"), access = t.optString("access_token");
            String id = steamId(refresh);
            if (access.isEmpty()) access = post("GenerateAccessTokenForApp", null, new JSONObject().put("refresh_token", refresh).put("steamid", id)).optString("access_token");
            boolean owned;
            try { owned = owns(access, id); } finally { end(access, refresh); }
            if (stopped) return;
            if (owned) app.getSharedPreferences(Launcher.PREFS, Context.MODE_PRIVATE).edit()
                    .putString(PREF_OWNER, String.valueOf(Long.parseLong(id) & 0xffffffffL)).commit();
            tell(() -> to.done(owned));
        } catch (IOException | JSONException | RuntimeException e) {
            Log.w("SteamLogin", "failed: " + e.getClass().getSimpleName());
            String why = e instanceof IOException ? app.getString(R.string.steam_no_net) : app.getString(R.string.steam_odd);
            tell(() -> to.failed(why));
        }
    }

    /** Shows codes until one is approved. A code runs out after a while; then a new one takes its place. */
    private JSONObject waitForApproval() throws IOException, JSONException {
        long end = System.currentTimeMillis() + GIVE_UP_MS;
        String name = "Death Stranding launcher, " + Build.MODEL;
        while (!stopped && System.currentTimeMillis() < end) {
            if (!front) { pause(1000); continue; }
            JSONObject s = post("BeginAuthSessionViaQR", null, new JSONObject().put("device_friendly_name", name).put("platform_type", 3)
                    .put("device_details", new JSONObject().put("device_friendly_name", name).put("platform_type", 3)).put("website_id", "Mobile"));
            String client = s.getString("client_id"), request = s.getString("request_id"), url = s.getString("challenge_url");
            show(url);
            long every = Math.max(1000, Math.min(15000, (long) (s.optDouble("interval", 5) * 1000)));
            int missed = 0;
            while (!stopped && System.currentTimeMillis() < end) {
                pause(every);
                if (stopped) break;
                JSONObject p;
                try {
                    p = post("PollAuthSessionStatus", null, new JSONObject().put("client_id", client).put("request_id", request));
                    missed = 0;
                } catch (IOException e) {
                    if (!front) missed = 0;
                    else if (++missed > 5) throw e;
                    continue;
                }
                if (!p.optString("refresh_token").isEmpty()) return p;
                if (result != 1) break;                             // ran out or was turned down: next code
                if (!p.optString("new_client_id").isEmpty()) client = p.getString("new_client_id");
                if (!p.optString("new_challenge_url").isEmpty()) show(p.getString("new_challenge_url"));
            }
        }
        if (!stopped) tell(() -> to.failed(app.getString(R.string.steam_timeout)));
        return null;
    }

    private void show(String url) throws JSONException {
        if (!url.startsWith("https://s.team/")) throw new JSONException("unexpected link");
        tell(() -> to.code(url));
    }

    /** The account a sign-in belongs to is written in the middle part of the token. */
    private static String steamId(String token) throws JSONException {
        String[] part = token.split("\\.");
        if (part.length != 3) throw new JSONException("token");
        String id = new JSONObject(new String(Base64.decode(part[1], Base64.URL_SAFE), StandardCharsets.UTF_8)).getString("sub");
        if (!id.matches("7656119[0-9]{10}")) throw new JSONException("account");
        return id;
    }

    private boolean owns(String access, String id) throws IOException, JSONException {
        JSONObject q = new JSONObject().put("steamid", id).put("appids_filter", new JSONArray().put(APP)).put("skip_unvetted_apps", false);
        JSONObject r = call("IPlayerService/GetOwnedGames/v1/?access_token=" + enc(access) + "&input_json=" + enc(q.toString()), null);
        if (!r.has("game_count")) throw new JSONException("no list of games");
        JSONArray games = r.optJSONArray("games");
        for (int i = 0; games != null && i < games.length(); i++) if (games.getJSONObject(i).optInt("appid") == APP) return true;
        return false;
    }

    /** Signs out again, so that nothing is left in the account's list of devices. */
    private void end(String access, String refresh) {
        try {
            post("RevokeToken", access, new JSONObject().put("token", refresh).put("revoke_action", 1));
            Log.i("SteamLogin", "sign-in ended, result " + result);
        } catch (IOException | JSONException e) {
            Log.w("SteamLogin", "sign-in not ended: " + e.getClass().getSimpleName());
        }
    }

    private static String enc(String s) throws IOException { return URLEncoder.encode(s, "UTF-8"); }

    private JSONObject post(String method, String access, JSONObject in) throws IOException, JSONException {
        return call(AUTH + method + "/v1/", (access == null ? "" : "access_token=" + enc(access) + "&") + "input_json=" + enc(in.toString()));
    }

    private JSONObject call(String path, String body) throws IOException, JSONException {
        HttpURLConnection c = (HttpURLConnection) new URL(HOST + path).openConnection();
        try {
            c.setConnectTimeout(15000);
            c.setReadTimeout(15000);
            c.setInstanceFollowRedirects(false);
            if (body != null) {
                c.setDoOutput(true);
                try (OutputStream o = c.getOutputStream()) { o.write(body.getBytes(StandardCharsets.UTF_8)); }
            }
            int http = c.getResponseCode();
            result = c.getHeaderFieldInt("X-eresult", 0);
            if (http != 200) throw new IOException("HTTP " + http);
            ByteArrayOutputStream b = new ByteArrayOutputStream();
            try (InputStream i = c.getInputStream()) {
                byte[] buf = new byte[8192];
                for (int n; (n = i.read(buf)) > 0 && b.size() < 1 << 20; ) b.write(buf, 0, n);
            }
            JSONObject r = new JSONObject(b.toString("UTF-8")).optJSONObject("response");
            return r == null ? new JSONObject() : r;
        } finally {
            c.disconnect();
        }
    }
}
