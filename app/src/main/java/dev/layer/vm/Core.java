package dev.layer.vm;
import java.io.IOException;

/** Handles for the Layer interpreters stay on the VM thread. */
final class Core {
    static {
        System.loadLibrary("layer");
    }
    static native void checkPrefix(String file) throws IOException;
    static native String inspect(String file) throws IOException;
    static native long open(String dir, int ram, boolean bootDisk, boolean externalInitrd, String command,
            int width, int height, boolean screenFirst, int target, String entry) throws IOException;
    static native void close(long handle);
    static native void sync(long handle) throws IOException;
    static native void save(long handle, String path, byte[] identity, byte[] console, long allowance)
            throws IOException;
    static native byte[] restore(long handle, String path, byte[] identity) throws IOException;
    static native int run(long handle, int budget, int idleScale) throws IOException;
    static native void key(long handle, int scan, int ascii, boolean down) throws IOException;
    static native int display(long handle);
    static native int pointer(long handle);
    static native void contact(long handle, int event) throws IOException;
    static native byte[] frame(long handle);
    static native int video(long handle, int[] pixels, boolean refresh);
    static native long count(long handle);

    private Core() {}
}
