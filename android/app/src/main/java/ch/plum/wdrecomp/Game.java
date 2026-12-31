package ch.plum.wdrecomp;

/** What differs between the games this app is built for (GAME_ID in build.gradle.kts, from W64_GAME). */
final class Game {
    static final boolean E33 = "e33".equals(BuildConfig.GAME_ID);
    /** Death Stranding is a Steam game and the launcher checks with Steam that the player owns it. The GOG copy of
     *  Expedition 33 has no copy protection and no account. */
    static final boolean STEAM = !E33;
    /** Expedition 33 runs on recompiled code only. */
    static final String DEFAULT_JIT = E33 ? "recomp" : "fex";

    static String jit(android.content.SharedPreferences p) { return E33 ? "recomp" : p.getString(Launcher.PREF_JIT, DEFAULT_JIT); }
    static boolean allowed(android.content.Context c) { return !STEAM || SteamLogin.owned(c); }

    private Game() { }
}
