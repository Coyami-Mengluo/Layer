package dev.layer.vm;

import java.io.*;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.function.IntPredicate;

/** Boot media verification and checkpoint attachment metadata. */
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

    // Keep the previous identity byte-for-byte for machines without extra volumes.
    // The base files can be shared. Writable overlays always belong to this VM.
    static void volumeIdentity(File folder, DataOutput out) throws IOException {
        File pointer = new File(folder, "volpath");
        File source = folder;
        if (pointer.isFile()) {
            if (pointer.length() > 511)
                throw new IOException("附加磁盘路径过长");
            String path = new String(java.nio.file.Files.readAllBytes(pointer.toPath()),
                    java.nio.charset.StandardCharsets.UTF_8).trim();
            if (path.isEmpty() || path.contains("..") || !new File(path).isAbsolute())
                throw new IOException("附加磁盘路径无效");
            source = new File(path);
            out.writeUTF("volpath");
            out.writeUTF(path);
        }
        for (int i = 0; i < 6; ++i) {
            String name = "vol" + i;
            File image = new File(source, name);
            if (i == 4 && !source.equals(folder) && !image.isFile())
                image = new File(source, "vol4_gfx.tar");
            volumeFile(image, out);
            if (i >= 2)
                volumeFile(new File(folder, name + ".delta"), out);
        }
    }

    private static void volumeFile(File file, DataOutput out) throws IOException {
        if (!file.isFile())
            return;
        out.writeUTF(file.getName());
        out.writeLong(file.length());
        out.writeLong(file.lastModified());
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
