package dev.layer.vm;
import java.io.IOException;

/** Handles for the Layer interpreters stay on the VM thread. */
final class Core {
    static final int RUN_STATUS = 3, DISPLAY_DIRTY = 4, ARM_SCANOUT = 8;
    static {
        System.loadLibrary("layer");
    }
    static native void checkPrefix(String file) throws IOException;
    static native String inspect(String file) throws IOException;
    static native long open(String dir, int ram, boolean bootDisk, boolean externalInitrd, String command,
            int width, int height, boolean screenFirst, int target, String entry, int cores, int gpu,boolean translate) throws IOException;
    static native void close(long handle);
    static native void sync(long handle) throws IOException;
    static native void save(long handle, String path, byte[] identity, byte[] console, long allowance)
            throws IOException;
    static native byte[] restore(long handle, String path, byte[] identity) throws IOException;
    static native boolean profiling();
    static native int run(long handle, int budget, int idleScale, int boost, boolean turns,
                          int moveMs, boolean fastTurns)
            throws IOException;
    static native long idleTicks(long handle);
    static native void key(long handle, int scan, int ascii, boolean down) throws IOException;
    static native int display(long handle);
    static native int pointer(long handle);
    static native void contact(long handle, int event) throws IOException;
    static native byte[] frame(long handle);
    static native int video(long handle, int[] pixels, boolean refresh);
    static native long stage(long handle,java.nio.ByteBuffer pixels,boolean refresh);
    static native boolean window(long handle,android.view.Surface surface) throws IOException;
    static native int publish(long handle,java.nio.ByteBuffer pointer,boolean refresh) throws IOException;
    static native long readbacks(long handle);
    static native int[] performanceThreads(long handle);
    static native long queued(long handle);
    static native int online(long handle);
    static native long translated(long handle);
    static native long draws(long handle);
    static native long graphicsErrors(long handle);
    static native long count(long handle);
    static native long ticks(long handle);
    static native int touchIndex(long handle);

    private Core() {}
}
