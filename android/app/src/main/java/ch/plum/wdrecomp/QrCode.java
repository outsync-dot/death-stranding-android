package ch.plum.wdrecomp;

import java.nio.charset.StandardCharsets;

/** A small QR code maker for short links: byte mode, error correction L, versions 3 to 5 (up to 106 characters), mask 0. */
final class QrCode {
    /** version, data codewords, error correction codewords, centre of the alignment pattern */
    private static final int[][] SIZES = { { 3, 55, 15, 22 }, { 4, 80, 20, 26 }, { 5, 108, 26, 30 } };
    private static final int FORMAT = 0x77C4;   // level L, mask 0, with its check bits

    private QrCode() { }

    /** Rows of dark modules, without the white border of 4 modules that a reader needs. */
    static boolean[][] make(String text) {
        byte[] s = text.getBytes(StandardCharsets.UTF_8);
        for (int[] z : SIZES) if (s.length + 2 <= z[1]) return draw(z, withCheck(data(s, z[1]), z[2]));
        throw new IllegalArgumentException("too long for a QR code: " + s.length);
    }

    private static int[] data(byte[] s, int size) {
        int[] d = new int[size];
        // 4 bits of mode (0100), 8 bits of length, the text, then 4 zero bits: everything sits half a byte off
        d[0] = 0x40 | s.length >> 4;
        d[1] = (s.length & 15) << 4;
        for (int i = 0; i < s.length; i++) {
            int b = s[i] & 255;
            d[i + 1] |= b >> 4;
            d[i + 2] = (b & 15) << 4;
        }
        for (int i = s.length + 2, k = 0; i < size; i++, k++) d[i] = k % 2 == 0 ? 0xEC : 0x11;
        return d;
    }

    private static int mul(int a, int b) {
        int r = 0;
        for (; b != 0; b >>= 1) {
            if ((b & 1) != 0) r ^= a;
            a <<= 1;
            if (a > 255) a ^= 0x11D;
        }
        return r;
    }

    private static int[] withCheck(int[] d, int n) {
        int[] gen = new int[n];                 // the generator without its leading 1, highest power first
        gen[n - 1] = 1;
        for (int i = 0, root = 1; i < n; i++, root = mul(root, 2))
            for (int j = 0; j < n; j++) gen[j] = mul(gen[j], root) ^ (j + 1 < n ? gen[j + 1] : 0);
        int[] rem = new int[n];
        for (int b : d) {
            int f = b ^ rem[0];
            System.arraycopy(rem, 1, rem, 0, n - 1);
            rem[n - 1] = 0;
            for (int j = 0; j < n; j++) rem[j] ^= mul(gen[j], f);
        }
        int[] all = java.util.Arrays.copyOf(d, d.length + n);
        System.arraycopy(rem, 0, all, d.length, n);
        return all;
    }

    private static boolean[][] draw(int[] z, int[] words) {
        int n = 17 + 4 * z[0];
        boolean[][] dark = new boolean[n][n], fixed = new boolean[n][n];
        for (int i = 0; i < n; i++) {
            put(dark, fixed, 6, i, i % 2 == 0);
            put(dark, fixed, i, 6, i % 2 == 0);
        }
        finder(dark, fixed, 3, 3);
        finder(dark, fixed, 3, n - 4);
        finder(dark, fixed, n - 4, 3);
        for (int y = -2; y <= 2; y++) for (int x = -2; x <= 2; x++)
            put(dark, fixed, z[3] + y, z[3] + x, Math.max(Math.abs(x), Math.abs(y)) != 1);
        for (int i = 0; i < 15; i++) {
            boolean b = (FORMAT >> i & 1) != 0;
            if (i < 6) put(dark, fixed, i, 8, b);
            else if (i < 8) put(dark, fixed, i + 1, 8, b);
            else if (i == 8) put(dark, fixed, 8, 7, b);
            else put(dark, fixed, 8, 14 - i, b);
            if (i < 8) put(dark, fixed, 8, n - 1 - i, b);
            else put(dark, fixed, n - 15 + i, 8, b);
        }
        put(dark, fixed, n - 8, 8, true);
        int bit = 0;
        boolean up = true;
        for (int right = n - 1; right > 0; right -= 2, up = !up) {
            if (right == 6) right = 5;
            for (int k = 0; k < n; k++) {
                int y = up ? n - 1 - k : k;
                for (int x = right; x > right - 2; x--) {
                    if (fixed[y][x]) continue;
                    boolean b = bit / 8 < words.length && (words[bit / 8] >> 7 - bit % 8 & 1) != 0;
                    dark[y][x] = b ^ (x + y) % 2 == 0;
                    bit++;
                }
            }
        }
        return dark;
    }

    private static void put(boolean[][] dark, boolean[][] fixed, int y, int x, boolean b) { dark[y][x] = b; fixed[y][x] = true; }

    private static void finder(boolean[][] dark, boolean[][] fixed, int cy, int cx) {
        for (int y = -4; y <= 4; y++) for (int x = -4; x <= 4; x++) {
            int d = Math.max(Math.abs(x), Math.abs(y));
            if (cy + y >= 0 && cy + y < dark.length && cx + x >= 0 && cx + x < dark.length) put(dark, fixed, cy + y, cx + x, d != 2 && d != 4);
        }
    }
}
