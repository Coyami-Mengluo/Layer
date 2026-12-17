package dev.layer.vm;

import java.io.*;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;

/** A single-use resume record bound to the VM and its attached media. */
final class Hibernation {
    private Hibernation() {}

    private static byte[] identity(Guest g) throws IOException {
        // Imported media are immutable within a machine. Identify the private
        // copy, its settings and the specific generation of each disk overlay.
        ByteArrayOutputStream data = new ByteArrayOutputStream();
        DataOutputStream out = new DataOutputStream(data);
        out.writeUTF(g.id);
        out.writeBoolean(g.lab64);
        out.writeBoolean(g.fromDisk);
        out.writeBoolean(g.externalInitrd);
        out.writeUTF(g.params);
        if (!g.entry.isEmpty()) {
            out.writeUTF(g.entry);
            out.writeInt(g.rootOverride);
        }
        out.writeInt(g.output);
        out.writeInt(g.ram);
        out.writeInt(g.screenWidth);
        out.writeInt(g.screenHeight);
        // Preserve the exact identity of earlier 1-vCPU, linear-framebuffer states.
        if(g.runningCores()!=1 || g.useVirtioGpu()){
            out.writeUTF("vCPU/GPU");
            out.writeInt(g.runningCores());
            out.writeBoolean(g.useVirtioGpu());
        }
        File folder = g.bootFolder();
        for (String name : new String[] {"base", "system.delta", "target", "target.delta", "initrd"}) {
            File f = name.equals("target") ? g.targetFile() : new File(folder, name);
            out.writeBoolean(f.isFile());
            out.writeLong(f.length());
            out.writeLong(f.lastModified());
        }
        VerifiedMedia.volumeIdentity(folder, out);
        out.flush();
        try {
            return MessageDigest.getInstance("SHA-256").digest(data.toByteArray());
        } catch (NoSuchAlgorithmException e) {
            throw new IOException("无法检查休眠记录", e);
        }
    }

    static void save(Guest g, long handle, byte[] console) throws IOException {
        if (g.sleeping())
            throw new IOException("已有休眠记录");
        File temp = new File(g.dir, "sleep.tmp");
        try {
            Core.sync(handle);
            // Apply a budget to the actual sparse stream, not the RAM setting.
            long allowance = Math.max(0L, g.dir.getUsableSpace() - (128L << 20));
            Core.save(handle, temp.getPath(), identity(g), console, allowance);
            if (!temp.renameTo(g.stateFile()))
                throw new IOException("未能保存休眠记录");
        } finally {
            if (temp.exists())
                temp.delete();
        }
    }

    static int load(Guest g, long handle, Terminal serial) throws IOException {
        byte[] record = Core.restore(handle, g.stateFile().getPath(), identity(g));
        return serial.restore(record);
    }

    // Consume only after a complete restore, but before the guest can mutate
    // a disk. A failed restore leaves the original record untouched.
    static void consume(Guest g) throws IOException {
        if (!g.stateFile().delete())
            throw new IOException("无法移除休眠记录");
    }
}
