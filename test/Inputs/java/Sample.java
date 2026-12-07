import java.util.function.IntUnaryOperator;

public class Sample {
    private int count;

    public Sample(int init) {
        this.count = init;
    }

    public synchronized int bump(int delta) {
        this.count += delta;
        return this.count;
    }

    private static String dec(int[] enc, int key) {
        char[] c = new char[enc.length];
        for (int i = 0; i < enc.length; i++) {
            c[i] = (char) (enc[i] ^ key);
        }
        return new String(c);
    }

    public static String greet(String who) {
        // "kraft" XOR 0x33 = {88, 65, 82, 85, 71}
        int[] enc = new int[] { 88, 65, 82, 85, 71 };
        return dec(enc, 0x33) + ":" + who;
    }

    public static int mbaAdd(int x, int y) {
        return (x ^ y) + 2 * (x & y);
    }

    public static long wideMix(long a, long b, double d) {
        long s = a + b;
        if (d > 1.5)
            return (s << 2) ^ (long) d;
        return s - b;
    }

    public static int safeDiv(int a, int b) {
        try {
            return a / b;
        } catch (ArithmeticException e) {
            return -1;
        }
    }

    public static int classify(int x) {
        switch (x) {
            case 10: return 1;
            case 200: return 2;
            case 3000: return 3;
            default: return 0;
        }
    }

    public static int denseSwitch(int x) {
        switch (x) {
            case 0: return 10;
            case 1: return 20;
            case 2: return 30;
            default: return -1;
        }
    }

    public static IntUnaryOperator makeAdder(int k) {
        return x -> x + k;
    }

    public static int[][] allocGrid(int r, int c) {
        return new int[r][c];
    }

    public static int checkObj(Object o) {
        if (o instanceof String)
            return ((String) o).length();
        return 0;
    }
}
