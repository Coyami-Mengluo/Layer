package dev.layer.vm;

import java.io.*;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.function.IntPredicate;

/** Whole-file check on the VM worker, before opening the private, read-only ISO. */
final class VerifiedMedia {
    // https://releases.ubuntu.com/22.04/SHA256SUMS  ubuntu-22.04.5-desktop-amd64.iso
    private static final long JAMMY_SIZE = 4762707968L;
    private static final String JAMMY =
            "bfd1cee02bc4f35db939e69b934ba49a39a378797ce9aee20f6e3e3e728fefbf";

    static String trial(File iso, String args, IntPredicate progress) {
        if ((args.equals(BootOptions.CASPER) || args.equals(BootOptions.NO_SNAP))
                && matches(iso, JAMMY_SIZE, JAMMY, progress))
            return args + " fsck.mode=skip";
        return args;
    }

    // Cancellation, unknown media, an I/O error or a changed file all leave the
    // default Casper integrity check enabled. Never persist a skip flag.
    static boolean matches(File file, long size, String expected, IntPredicate progress) {
        if (size <= 0 || file.length() != size || expected.length() != 64)
            return false;
        try (InputStream in = new FileInputStream(file)) {
            MessageDigest sha = MessageDigest.getInstance("SHA-256");
            byte[] block = new byte[1 << 20];
            long total = 0;
            int last = -1;
            while (total < size) {
                int percent = (int) (100 * total / size);
                if (percent != last && !progress.test(percent))
                    return false;
                last = percent;
                int count = in.read(block, 0, (int) Math.min(size - total, block.length));
                if (count <= 0)
                    return false;
                sha.update(block, 0, count);
                total += count;
            }
            if (in.read() != -1)
                return false;
            byte[] digest = sha.digest();
            for (int i = 0; i < digest.length; i++) {
                if ((digest[i] & 255) != Integer.parseInt(expected.substring(i * 2, i * 2 + 2), 16))
                    return false;
            }
            return true;
        } catch (IOException | NoSuchAlgorithmException e) {
            return false;
        }
    }
}
