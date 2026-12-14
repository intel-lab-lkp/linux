// SPDX-License-Identifier: GPL-2.0
import java.io.FileInputStream;
import java.io.FileWriter;
import java.io.InputStream;
import java.util.Arrays;

public class PerfJit {
    public static class First implements Runnable {
        public static volatile int value;
        public void run() {
            value += 1; // TRACE
            value += 2; // TRACE
            value += 3; // TRACE
            value += 0; // Give the last checked line a DWARF end address.
        }
    }

    public static class Second implements Runnable {
        public static volatile int value;
        public void run() {
            value += 4; // TRACE
            value += 5; // TRACE
            value += 6; // TRACE
            value += 0; // Give the last checked line a DWARF end address.
        }
    }

    static FileWriter control;
    static FileInputStream ack;

    static void command(String command) throws Exception {
        if (control != null) {
            control.write(command + "\n");
            control.flush();
            // perf writes sizeof("ack\n"), including the trailing NUL.
            byte[] reply = new byte[5];
            if (ack.readNBytes(reply, 0, reply.length) != reply.length ||
                !Arrays.equals(reply, new byte[] {'a', 'c', 'k', '\n', 0}))
                throw new Exception("Missing perf control ack");
        }
    }

    static void phase(String name, int repeats) throws Exception {
        byte[] code;
        try (InputStream in = PerfJit.class.getResourceAsStream("PerfJit$" + name + ".class")) {
            code = in.readAllBytes();
        }
        // A fresh loader allows this class and its compiled code to be reclaimed.
        Class<?> block = new ClassLoader(null) {
            Class<?> load() { return defineClass(null, code, 0, code.length); }
        }.load();
        Runnable work = (Runnable) block.getConstructor().newInstance();
        for (int i = 0; i < 20000; i++)
            work.run();
        command("enable");
        for (int i = 0; i < repeats; i++)
            work.run();
        command("disable");
    }

    public static void main(String[] args) throws Exception {
        if (args.length >= 2) {
            control = new FileWriter(args[0]);
            ack = new FileInputStream(args[1]);
        }
        int rounds = args.length >= 3 ? Integer.parseInt(args[2]) : 8;
        int repeats = args.length >= 4 ? Integer.parseInt(args[3]) : 1;
        // Warm up the FIFO path before enabling trace for the first method.
        command("disable");
        for (int i = 0; i < rounds * 2; i++) {
            phase(i % 2 == 0 ? "First" : "Second", repeats);
            for (int gc = 0; gc < 3; gc++) {
                System.gc();
                Thread.sleep(20);
            }
        }
        if (control != null) {
            control.close();
            ack.close();
        }
    }
}
