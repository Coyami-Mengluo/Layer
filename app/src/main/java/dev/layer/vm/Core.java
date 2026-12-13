package dev.layer.vm;
import java.io.IOException;

/** Entry points into Layer's own x86 interpreter. Handles stay on the VM thread. */
final class Core {
    static {
        System.loadLibrary("layer");
    }
    static native String inspect(String file) throws IOException;
    static native long open(String dir, int ram, boolean bootDisk, boolean externalInitrd, String command)
            throws IOException;
    static native void close(long handle);
    static native int run(long handle, int budget) throws IOException;
    static native void key(long handle, int scan, int ascii, boolean down) throws IOException;
    static native int display(long handle);
    static native byte[] frame(long handle);
    static native long count(long handle);

    private Core() {}
}
