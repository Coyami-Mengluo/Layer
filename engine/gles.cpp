#include "gles.h"
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace layer::gfx {
namespace {
#ifdef _WIN32
Ptr module(bool display) {
    // Desktop validation is opt-in. An explicit local driver directory
    // keeps both libraries and their dependencies out of the image path.
    std::wstring dir(32768,0);
    auto n=GetEnvironmentVariableW(L"LAYER_EGL_DIR",dir.data(),DWORD(dir.size()));
    if(n<3 || n>=dir.size() || dir[1]!=L':' || (dir[2]!=L'\\' && dir[2]!=L'/'))
        throw Error("Set LAYER_EGL_DIR to an absolute EGL driver directory");
    dir.resize(n);
    dir+=display?L"\\libEGL.dll":L"\\libGLESv2.dll";
    return LoadLibraryExW(dir.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}
void unload(Ptr p){if(p)FreeLibrary(static_cast<HMODULE>(p));}
template<typename F> void bind(Ptr lib,F& fn,const char* name){
    fn=reinterpret_cast<F>(GetProcAddress(static_cast<HMODULE>(lib),name));
    if(!fn)throw Error(std::string("Missing GL entry point ")+name);
}
#else
Ptr module(bool display){
#ifdef __ANDROID__
    return dlopen(display?"libEGL.so":"libGLESv3.so",RTLD_LOCAL|RTLD_NOW);
#else
    return dlopen(display?"libEGL.so.1":"libGLESv2.so.2",RTLD_LOCAL|RTLD_NOW);
#endif
}
void unload(Ptr p){if(p)dlclose(p);}
template<typename F> void bind(Ptr lib,F& fn,const char* name){
    fn=reinterpret_cast<F>(dlsym(lib,name));
    if(!fn)throw Error(std::string("Missing GL entry point ")+name);
}
#endif
} // namespace

Gl::Gl(){
    try{
        apiModule=module(false);
        eglModule=module(true);
        if(!eglModule || !apiModule)throw Error("无法载入 OpenGL ES");
        bind(eglModule,eglGetDisplay,"eglGetDisplay");
        bind(eglModule,eglInitialize,"eglInitialize");
        bind(eglModule,eglBindAPI,"eglBindAPI");
        bind(eglModule,eglChooseConfig,"eglChooseConfig");
        bind(eglModule,eglCreatePbufferSurface,"eglCreatePbufferSurface");
        bind(eglModule,eglCreateWindowSurface,"eglCreateWindowSurface");
        bind(eglModule,eglSwapBuffers,"eglSwapBuffers");
        bind(eglModule,eglSwapInterval,"eglSwapInterval");
        bind(eglModule,eglQuerySurface,"eglQuerySurface");
        bind(eglModule,eglCreateContext,"eglCreateContext");
        bind(eglModule,eglMakeCurrent,"eglMakeCurrent");
        bind(eglModule,eglDestroyContext,"eglDestroyContext");
        bind(eglModule,eglDestroySurface,"eglDestroySurface");
        bind(eglModule,eglTerminate,"eglTerminate");
        bind(eglModule,eglGetError,"eglGetError");
        auto ensure=[&](bool ok,const char* step){
            if(!ok)throw Error(std::string("EGL ")+step+" ("+std::to_string(eglGetError())+")");
        };
        display=eglGetDisplay(nullptr);
        int major=0,minor=0;
        if(!display || !eglInitialize(display,&major,&minor)){
            display=nullptr;
            ensure(false,"display");
        }
        ensure(eglBindAPI(0x30a0),"OpenGL ES");
        constexpr int none=0x3038;
        int configList[]={0x3033,1,0x3040,0x40,0x3024,8,0x3023,8,0x3022,8,none};
        auto choose=[&](){
            int count=0;
#ifdef __ANDROID__
            // A window-capable config lets the offscreen context stream
            // directly to a platform BufferQueue when the UI is present.
            configList[1]=5;
            if(eglChooseConfig(display,configList,&config,1,&count) && count)return true;
            eglGetError();
            configList[1]=1;
#endif
            return eglChooseConfig(display,configList,&config,1,&count) && count;
        };
        if(!choose()){
            // Some EGL 1.4 drivers have ES 3 contexts but advertise only
            // the ES 2 config bit. Still require an actual ES 3 context.
            eglGetError();
            configList[3]=4;
            if(!choose())
                throw Error("无法创建 3D 画面，请改用 VirtIO 2D");
        }
        const int dimensions[]={0x3057,1,0x3056,1,none};
        surface=eglCreatePbufferSurface(display,config,dimensions);
        ensure(surface,"offscreen buffer");
        const int args[]={0x3098,3,none};
        context=eglCreateContext(display,config,nullptr,args);
        if(!context)throw Error("无法创建 OpenGL ES 3.0 上下文，请改用 VirtIO 2D");
        ensure(eglMakeCurrent(display,surface,surface,context),"bind");
        bind(apiModule,GetString,"glGetString");
        bind(apiModule,GetError,"glGetError");
        bind(apiModule,GetIntegerv,"glGetIntegerv");
        bind(apiModule,Viewport,"glViewport");
        bind(apiModule,Scissor,"glScissor");
        bind(apiModule,Enable,"glEnable");
        bind(apiModule,Disable,"glDisable");
        bind(apiModule,Clear,"glClear");
        bind(apiModule,ClearColor,"glClearColor");
        bind(apiModule,ClearDepthf,"glClearDepthf");
        bind(apiModule,ClearStencil,"glClearStencil");
        bind(apiModule,ColorMask,"glColorMask");
        bind(apiModule,DepthMask,"glDepthMask");
        bind(apiModule,DepthFunc,"glDepthFunc");
        bind(apiModule,DepthRangef,"glDepthRangef");
        bind(apiModule,BlendFuncSeparate,"glBlendFuncSeparate");
        bind(apiModule,BlendEquationSeparate,"glBlendEquationSeparate");
        bind(apiModule,BlendColor,"glBlendColor");
        bind(apiModule,CullFace,"glCullFace");
        bind(apiModule,FrontFace,"glFrontFace");
        bind(apiModule,StencilMaskSeparate,"glStencilMaskSeparate");
        bind(apiModule,StencilOpSeparate,"glStencilOpSeparate");
        bind(apiModule,StencilFuncSeparate,"glStencilFuncSeparate");
        bind(apiModule,Flush,"glFlush");
        bind(apiModule,Finish,"glFinish");
        bind(apiModule,PixelStorei,"glPixelStorei");
        bind(apiModule,GenTextures,"glGenTextures");
        bind(apiModule,DeleteTextures,"glDeleteTextures");
        bind(apiModule,BindTexture,"glBindTexture");
        bind(apiModule,ActiveTexture,"glActiveTexture");
        bind(apiModule,TexParameteri,"glTexParameteri");
        bind(apiModule,TexImage2D,"glTexImage2D");
        bind(apiModule,TexSubImage2D,"glTexSubImage2D");
        bind(apiModule,GenerateMipmap,"glGenerateMipmap");
        bind(apiModule,GenFramebuffers,"glGenFramebuffers");
        bind(apiModule,DeleteFramebuffers,"glDeleteFramebuffers");
        bind(apiModule,BindFramebuffer,"glBindFramebuffer");
        bind(apiModule,FramebufferTexture2D,"glFramebufferTexture2D");
        bind(apiModule,CheckFramebufferStatus,"glCheckFramebufferStatus");
        bind(apiModule,BlitFramebuffer,"glBlitFramebuffer");
        bind(apiModule,ReadPixels,"glReadPixels");
        bind(apiModule,GenBuffers,"glGenBuffers");
        bind(apiModule,DeleteBuffers,"glDeleteBuffers");
        bind(apiModule,BindBuffer,"glBindBuffer");
        bind(apiModule,BufferData,"glBufferData");
        bind(apiModule,BufferSubData,"glBufferSubData");
        bind(apiModule,EnableVertexAttribArray,"glEnableVertexAttribArray");
        bind(apiModule,DisableVertexAttribArray,"glDisableVertexAttribArray");
        bind(apiModule,VertexAttribPointer,"glVertexAttribPointer");
        bind(apiModule,VertexAttrib4fv,"glVertexAttrib4fv");
        bind(apiModule,DrawArrays,"glDrawArrays");
        bind(apiModule,DrawElements,"glDrawElements");
        bind(apiModule,CreateProgram,"glCreateProgram");
        bind(apiModule,CreateShader,"glCreateShader");
        bind(apiModule,ShaderSource,"glShaderSource");
        bind(apiModule,CompileShader,"glCompileShader");
        bind(apiModule,GetShaderiv,"glGetShaderiv");
        bind(apiModule,GetShaderInfoLog,"glGetShaderInfoLog");
        bind(apiModule,AttachShader,"glAttachShader");
        bind(apiModule,LinkProgram,"glLinkProgram");
        bind(apiModule,GetProgramiv,"glGetProgramiv");
        bind(apiModule,GetProgramInfoLog,"glGetProgramInfoLog");
        bind(apiModule,UseProgram,"glUseProgram");
        bind(apiModule,DeleteShader,"glDeleteShader");
        bind(apiModule,DeleteProgram,"glDeleteProgram");
        bind(apiModule,GetUniformLocation,"glGetUniformLocation");
        bind(apiModule,Uniform1i,"glUniform1i");
        bind(apiModule,Uniform1f,"glUniform1f");
        bind(apiModule,Uniform4fv,"glUniform4fv");
        const u8* device=GetString(0x1f01);
        major=0;
        GetIntegerv(0x821b,&major);
        GetIntegerv(0x0d33,&sizeLimit);
        GetIntegerv(0x8869,&attributes);
        if(!device || major<3 || attributes<16 || sizeLimit<2048 || GetError())
            throw Error("3D 需要 OpenGL ES 3.0");
        name=reinterpret_cast<const char*>(device);
        PixelStorei(0x0d05,1);
        PixelStorei(0x0cf5,1);
    }catch(...){
        close();
        throw;
    }
}
Gl::~Gl(){close();}
bool Gl::attach(Ptr target){
    // Called on the EGL owner thread. Keep the original pbuffer alive so
    // a lost/rotated Android surface never discards guest context state.
    if(window){
        bool ok=eglMakeCurrent(display,surface,surface,context);
        eglDestroySurface(display,window);
        window=nullptr;
        if(!ok)return false;
    }
    if(!target)return true;
    window=eglCreateWindowSurface(display,config,target,nullptr);
    if(!window)return false;
    if(!eglMakeCurrent(display,window,window,context)){
        eglDestroySurface(display,window);
        window=nullptr;
        return false;
    }
    eglSwapInterval(display,0);
    return true;
}
bool Gl::extent(int& w,int& h){
    return window && eglQuerySurface(display,window,0x3057,&w)
        && eglQuerySurface(display,window,0x3056,&h) && w>0 && h>0;
}
bool Gl::swap(){return window && eglSwapBuffers(display,window);}
void Gl::close() noexcept {
    if(display){
        if(context){
            eglMakeCurrent(display,nullptr,nullptr,nullptr);
            eglDestroyContext(display,context);
        }
        if(window)eglDestroySurface(display,window);
        if(surface)eglDestroySurface(display,surface);
        eglTerminate(display);
    }
    unload(eglModule);
    unload(apiModule);
}
} // namespace layer::gfx
