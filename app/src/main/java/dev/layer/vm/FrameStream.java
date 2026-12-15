package dev.layer.vm;

import android.graphics.SurfaceTexture;
import android.os.SystemClock;
import android.view.Surface;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import static android.opengl.GLES11Ext.GL_TEXTURE_EXTERNAL_OES;
import static android.opengl.GLES20.*;

/**
 * The native EGL context publishes to the producer end of this queue.
 * Only GLSurfaceView's render thread acquires buffers. Android owns the
 * allocation, GPU fences and lifetime of each image in flight.
 */
final class FrameStream {
    static final int FRAME=1, POINTER_ONLY=3, NEW_SHAPE=4;
    private static final String VS =
        "attribute vec2 p; uniform vec4 box; uniform mat4 image; uniform vec4 cursor;"+
        "varying vec2 uv; varying vec2 arrow;"+
        "void main(){vec2 a=box.xy+p*box.zw;gl_Position=vec4(2.*a.x-1.,1.-2.*a.y,0.,1.);"+
        "uv=(image*vec4(p,0.,1.)).xy;arrow=p*cursor.xy+cursor.zw;}";
    private static final String FS =
        "#extension GL_OES_EGL_image_external : require\n"+
        "precision highp float; uniform samplerExternalOES layer; uniform sampler2D pointer;"+
        "varying vec2 uv; varying vec2 arrow;void main(){vec3 c=texture2D(layer,uv).rgb;"+
        "if(all(greaterThanEqual(arrow,vec2(0.)))&&all(lessThan(arrow,vec2(1.)))){"+
        "vec4 p=texture2D(pointer,arrow);c=mix(c,p.bgr,p.a);}gl_FragColor=vec4(c,1.);}";

    final ByteBuffer pointer=ByteBuffer.allocateDirect(16+64*64*4).order(ByteOrder.nativeOrder());
    final Surface surface;
    private final SurfaceTexture source;
    private final int program,texture,cursor,position,box,image,arrow;
    private final float[] transform=new float[16];
    boolean queued;
    boolean cursorDirty=true;
    private int samples;
    private long start;
    private volatile long last;
    private volatile int rate;

    FrameStream(int width,int height) {
        program=GpuScreen.link(VS,FS);
        position=glGetAttribLocation(program,"p");
        box=glGetUniformLocation(program,"box");
        image=glGetUniformLocation(program,"image");
        arrow=glGetUniformLocation(program,"cursor");
        glUseProgram(program);
        glUniform1i(glGetUniformLocation(program,"layer"),0);
        glUniform1i(glGetUniformLocation(program,"pointer"),1);
        int[] names=new int[2];
        glGenTextures(2,names,0);
        texture=names[0];
        cursor=names[1];
        configure(GL_TEXTURE_EXTERNAL_OES,texture);
        configure(GL_TEXTURE_2D,cursor);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,64,64,0,GL_RGBA,GL_UNSIGNED_BYTE,null);
        if(glGetError()!=GL_NO_ERROR)throw new IllegalStateException("external texture");
        source=new SurfaceTexture(texture);
        try {
            source.setDefaultBufferSize(width,height);
            surface=new Surface(source);
        } catch(RuntimeException | OutOfMemoryError e){
            source.release();
            throw e;
        }
    }

    private static void configure(int type,int texture) {
        glBindTexture(type,texture);
        glTexParameteri(type,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
        glTexParameteri(type,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
        glTexParameteri(type,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
        glTexParameteri(type,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    }

    int fps() {
        return SystemClock.uptimeMillis()-last<1500?rate:0;
    }

    void draw(float left,float top,float width,float height,FloatBuffer quad) {
        glUseProgram(program);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES,texture);
        if(queued) {
            source.updateTexImage();
            source.getTransformMatrix(transform);
            queued=false;
            long now=SystemClock.uptimeMillis();
            if(start==0 || now-last>1500){start=now;samples=0;rate=0;}
            else {
                ++samples;
                if(now-start>=1000) {
                    rate=(int)Math.round(1000.0*samples/(now-start));
                    samples=0;
                    start=now;
                }
            }
            last=now;
        }
        glUniformMatrix4fv(image,1,false,transform,0);
        glUniform4f(box,left,top,width,height);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D,cursor);
        int w=pointer.getInt(8),h=pointer.getInt(12);
        if(w>0 && h>0) {
            glUniform4f(arrow,w/64f,h/64f,-pointer.getInt(0)/64f,-pointer.getInt(4)/64f);
            if(cursorDirty){
                pointer.position(16);
                glTexSubImage2D(GL_TEXTURE_2D,0,0,0,64,64,GL_RGBA,GL_UNSIGNED_BYTE,pointer);
                pointer.position(0);
                cursorDirty=false;
            }
        } else glUniform4f(arrow,0,0,-1,-1);
        glActiveTexture(GL_TEXTURE0);
        glVertexAttribPointer(position,2,GL_FLOAT,false,0,quad);
        glEnableVertexAttribArray(position);
        glDrawArrays(GL_TRIANGLE_STRIP,0,4);
        glDisableVertexAttribArray(position);
        if(glGetError()!=GL_NO_ERROR)throw new IllegalStateException("stream draw");
    }

    void close(){
        surface.release();
        source.release();
    }
}
