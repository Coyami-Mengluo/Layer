package dev.layer.vm;

import android.content.Context;
import android.opengl.GLSurfaceView;
import android.os.SystemClock;
import android.util.Log;
import static android.opengl.GLES20.*;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.concurrent.locks.ReentrantLock;
import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;

/** The guest supplies BGRX scanlines. Only the presentation thread owns GL objects. */
final class GpuScreen extends GLSurfaceView implements GLSurfaceView.Renderer {
    final int width,height;
    private final ReentrantLock changes=new ReentrantLock();
    private final Object layout=new Object();
    private final FloatBuffer quad=ByteBuffer.allocateDirect(32).order(ByteOrder.nativeOrder()).asFloatBuffer();
    private ByteBuffer pixels;
    private int dirtyTop,dirtyEnd,dirtyLeft,dirtyRight;
    private boolean subImage;
    private float x,y,w=1,h=1;
    private int program,texture,position,box,viewW,viewH;
    private volatile boolean failed;
    private volatile String renderer;
    private final boolean allowStream;
    private volatile FrameStream stream;
    private FrameStream bound;
    private volatile boolean direct;
    private final Pacer.Frames submitted=new Pacer.Frames(), drawn=new Pacer.Frames();
    private boolean refreshAfterLoss;
    private static final String VERTEX =
        "attribute vec2 p;uniform vec4 box;varying vec2 uv;"+
        "void main(){uv=p;vec2 a=box.xy+p*box.zw;gl_Position=vec4(a.x*2.-1.,1.-a.y*2.,0.,1.);}";
    private static final String FRAGMENT =
        "precision mediump float;uniform sampler2D scanout;varying vec2 uv;"+
        "void main(){gl_FragColor=vec4(texture2D(scanout,uv).bgr,1.);}";

    GpuScreen(Context context,int width,int height,boolean allowStream) {
        super(context);
        this.allowStream=allowStream;
        this.width=width;
        this.height=height;
        dirtyTop=height;
        dirtyLeft=width;
        quad.put(new float[]{0,0,1,0,0,1,1,1}).position(0);
        setEGLContextClientVersion(2);
        setRenderer(this);
        setRenderMode(RENDERMODE_WHEN_DIRTY);
        setPreserveEGLContextOnPause(true);
    }
    boolean available(){return !failed;}
    String device(){return renderer;}
    boolean direct(){return direct;}
    int submitted(long now){return submitted.count(now);}
    int drawn(long now){return drawn.count(now);}
    void resetRates(){
        submitted.reset();
        drawn.reset();
    }
    private void releaseStream() {
        if(stream!=null) {
            stream.close();
            stream=null;
        }
        direct=false;
        resetRates();
        refreshAfterLoss=true;
    }
    @Override protected void onDetachedFromWindow() {
        super.onDetachedFromWindow();
        changes.lock();
        try {releaseStream();}
        finally {changes.unlock();}
    }
    private void fallback(String why){
        failed=true;
        Log.w("LayerDisplay","Bitmap fallback: "+why);
    }

    // Called only by the VM thread. Coalesce writes until the next swap.
    int stage(long handle, boolean refresh,boolean last) throws java.io.IOException {
        if(failed)return -1;
        // The VM keeps accumulating damage while the driver owns this
        // buffer. Wait only when changing modes or submitting the final frame.
        if(refresh||last)changes.lock();
        else if(!changes.tryLock())return 0;
        long rect;
        try {
            if(allowStream) {
                if(bound!=stream){
                    boolean attached=Core.window(handle,stream==null?null:stream.surface);
                    if(stream!=null && !attached){
                        Log.w("LayerDisplay","No EGL window, using staged frames");
                        releaseStream();
                    }
                    bound=stream;
                    if(attached)Log.i("LayerDisplay","GPU stream attached");
                    refresh=true;
                }
                refresh|=refreshAfterLoss;
                refreshAfterLoss=false;
                if(bound!=null) {
                    // Never queue behind an unconsumed frame. The virtual
                    // GPU retains pending damage until our next opportunity.
                    if(bound.queued && !last)return 0;
                    int status=Core.publish(handle,bound.pointer,refresh);
                    if(status==0)return 0;
                    int kind=status&3;
                    if(status>0 && (kind==FrameStream.FRAME || kind==FrameStream.POINTER_ONLY)){
                        if(kind==FrameStream.FRAME){
                            bound.queued=true;
                            submitted.record(SystemClock.uptimeMillis());
                        }
                        bound.cursorDirty|=(status&FrameStream.NEW_SHAPE)!=0;
                        direct=true;
                        requestRender();
                        // The pointer is a separate overlay. Reporting a full
                        // video update here would block desktop damage for
                        // another frame period even after a long idle.
                        return kind==FrameStream.FRAME ? height : 0;
                    }
                    if(status<0){
                        Log.w("LayerDisplay","GPU stream lost, restoring staged frames");
                        releaseStream();
                        bound=null;
                        refresh=true;
                    }
                    refresh|=direct;
                    if(direct)resetRates();
                    direct=false;
                }
            }
            if(pixels==null){
                try{pixels=ByteBuffer.allocateDirect(width*height*4);}
                catch(OutOfMemoryError e){fallback("buffer");return -1;}
            }
            rect=Core.stage(handle,pixels,refresh);
            if(rect<0){fallback("layout");return -1;}
            if(rect==0)return 0;
            dirtyLeft=Math.min(dirtyLeft,(int)(rect>>>48));
            dirtyRight=Math.max(dirtyRight,(int)(rect>>>32)&65535);
            dirtyTop=Math.min(dirtyTop,(int)(rect>>>16)&65535);
            dirtyEnd=Math.max(dirtyEnd,(int)rect&65535);
        }finally{changes.unlock();}
        requestRender();
        return (int)rect;
    }

    // The overlay shares a viewport with input, including pinch and pan.
    void viewport(float left,float top,float width,float height,int viewWidth,int viewHeight) {
        if(viewWidth<=0 || viewHeight<=0 || failed)return;
        float a=left/viewWidth,b=top/viewHeight,c=width/viewWidth,d=height/viewHeight;
        synchronized(layout) {
            if(x==a && y==b && w==c && h==d)return;
            x=a;y=b;w=c;h=d;
        }
        requestRender();
    }

    private static int compile(int type,String source) {
        int shader=glCreateShader(type);
        glShaderSource(shader,source);
        glCompileShader(shader);
        int[] success=new int[1];
        glGetShaderiv(shader,GL_COMPILE_STATUS,success,0);
        if(success[0]==0)throw new IllegalStateException(glGetShaderInfoLog(shader));
        return shader;
    }

    static int link(String vertex,String fragment) {
            int vs=compile(GL_VERTEX_SHADER,vertex),fs=compile(GL_FRAGMENT_SHADER,fragment);
            int program=glCreateProgram();
            glAttachShader(program,vs);glAttachShader(program,fs);
            glLinkProgram(program);
            glDeleteShader(vs);glDeleteShader(fs);
            int[] out=new int[1];
            glGetProgramiv(program,GL_LINK_STATUS,out,0);
            if(out[0]==0)throw new IllegalStateException(glGetProgramInfoLog(program));
            return program;
    }
    @Override public void onSurfaceCreated(GL10 gl,EGLConfig config) {
        if(failed)return;
        try{
            int[] out=new int[1];
            program=link(VERTEX,FRAGMENT);
            glUseProgram(program);
            position=glGetAttribLocation(program,"p");
            box=glGetUniformLocation(program,"box");
            glUniform1i(glGetUniformLocation(program,"scanout"),0);
            glGenTextures(1,out,0);
            texture=out[0];
            glBindTexture(GL_TEXTURE_2D,texture);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
            glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,width,height,0,GL_RGBA,GL_UNSIGNED_BYTE,null);
            glClearColor(3/255f,6/255f,13/255f,1);
            if(glGetError()!=GL_NO_ERROR)throw new IllegalStateException("texture");
            String version=glGetString(GL_VERSION),ext=glGetString(GL_EXTENSIONS);
            subImage=(version!=null && version.startsWith("OpenGL ES 3."))
                    || (ext!=null && (" "+ext+" ").contains(" GL_EXT_unpack_subimage "));
            changes.lock();
            try{
                if(pixels!=null){dirtyTop=dirtyLeft=0;dirtyEnd=height;dirtyRight=width;}
                if(allowStream){
                    releaseStream();
                    if(ext!=null && (" "+ext+" ").contains(" GL_OES_EGL_image_external ")){
                        try{stream=new FrameStream(width,height);}
                        catch(RuntimeException|OutOfMemoryError error){
                            Log.w("LayerDisplay","Using staged frames",error);
                            glGetError();
                        }
                    }
                }
            } finally {changes.unlock();}
            renderer=glGetString(GL_RENDERER);
            Log.i("LayerDisplay","OpenGL ES "+renderer+" "+width+"x"+height+" partial="+subImage);
        }catch(RuntimeException e){fallback(e.toString());}
    }
    @Override public void onSurfaceChanged(GL10 gl,int width,int height) {
        viewW=width;viewH=height;
    }
    @Override public void onDrawFrame(GL10 gl) {
        if(failed || viewW<=0 || viewH<=0)return;
        try{
            glViewport(0,0,viewW,viewH);
            glClear(GL_COLOR_BUFFER_BIT);
            changes.lock();
            try{
                if(direct && stream!=null){
                    try {
                        boolean fresh=stream.queued;
                        synchronized(layout){stream.draw(x,y,w,h,quad);}
                        // Exclude cursor-only moves and local viewport redraws.
                        if(fresh)drawn.record(SystemClock.uptimeMillis());
                    } catch(RuntimeException error){
                        Log.w("LayerDisplay","Returning to staged display",error);
                        releaseStream();
                        glGetError();
                    }
                    return;
                }
                if(pixels==null)return;
                glUseProgram(program);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D,texture);
                if(dirtyTop<dirtyEnd){
                    int left=subImage?dirtyLeft:0;
                    int span=subImage?dirtyRight-left:width;
                    boolean partial=span!=width;
                    if(partial)glPixelStorei(android.opengl.GLES30.GL_UNPACK_ROW_LENGTH,width);
                    pixels.position(4*(width*dirtyTop+left));
                    glTexSubImage2D(GL_TEXTURE_2D,0,left,dirtyTop,span,dirtyEnd-dirtyTop,
                            GL_RGBA,GL_UNSIGNED_BYTE,pixels);
                    pixels.position(0);
                    if(partial)glPixelStorei(android.opengl.GLES30.GL_UNPACK_ROW_LENGTH,0);
                    dirtyTop=height;dirtyLeft=width;dirtyRight=dirtyEnd=0;
                }
            }finally{changes.unlock();}
            synchronized(layout){
                glUniform4f(box,x,y,w,h);
            }
            glVertexAttribPointer(position,2,GL_FLOAT,false,0,quad);
            glEnableVertexAttribArray(position);
            glDrawArrays(GL_TRIANGLE_STRIP,0,4);
            if(glGetError()!=GL_NO_ERROR)fallback("draw");
        } catch(RuntimeException e){fallback(e.toString());}
    }
}
