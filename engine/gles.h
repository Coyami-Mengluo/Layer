#pragma once
#include "media.h"
#include <cstddef>

namespace layer::gfx {
using Id=u32;
using Ptr=void*;

// A private off-screen context. Host entry points come exclusively from the
// platform's EGL/GLES libraries. Never accept library names or native handles
// from a guest. The Android display surface has a different context and owner.
class Gl {
    Ptr eglModule=nullptr,apiModule=nullptr,display=nullptr,surface=nullptr,context=nullptr;
    Ptr config=nullptr,window=nullptr;
    Ptr (*eglCreateWindowSurface)(Ptr,Ptr,Ptr,const int*)=nullptr;
    Id (*eglSwapBuffers)(Ptr,Ptr)=nullptr;
    Id (*eglSwapInterval)(Ptr,int)=nullptr;
    Id (*eglQuerySurface)(Ptr,Ptr,int,int*)=nullptr;
    Ptr (*eglGetDisplay)(Ptr)=nullptr;
    Id (*eglInitialize)(Ptr,int*,int*)=nullptr;
    Id (*eglBindAPI)(Id)=nullptr;
    Id (*eglChooseConfig)(Ptr,const int*,Ptr*,int,int*)=nullptr;
    Ptr (*eglCreatePbufferSurface)(Ptr,Ptr,const int*)=nullptr;
    Ptr (*eglCreateContext)(Ptr,Ptr,Ptr,const int*)=nullptr;
    Id (*eglMakeCurrent)(Ptr,Ptr,Ptr,Ptr)=nullptr;
    Id (*eglDestroyContext)(Ptr,Ptr)=nullptr;
    Id (*eglDestroySurface)(Ptr,Ptr)=nullptr;
    Id (*eglTerminate)(Ptr)=nullptr;
    Id (*eglGetError)()=nullptr;
    void close() noexcept;
  public:
    Gl();
    ~Gl();
    Gl(const Gl&)=delete;
    Gl& operator=(const Gl&)=delete;
    bool attach(Ptr nativeWindow);
    bool extent(int& width,int& height);
    bool swap();
    std::string name;
    int sizeLimit=0, attributes=0;
    const u8* (*GetString)(Id)=nullptr;
    Id (*GetError)()=nullptr;
    void (*GetIntegerv)(Id,int*)=nullptr;
    void (*Viewport)(int,int,int,int)=nullptr;
    void (*Scissor)(int,int,int,int)=nullptr;
    void (*Enable)(Id)=nullptr;
    void (*Disable)(Id)=nullptr;
    void (*Clear)(Id)=nullptr;
    void (*ClearColor)(float,float,float,float)=nullptr;
    void (*ClearDepthf)(float)=nullptr;
    void (*ClearStencil)(int)=nullptr;
    void (*ColorMask)(u8,u8,u8,u8)=nullptr;
    void (*DepthMask)(u8)=nullptr;
    void (*DepthFunc)(Id)=nullptr;
    void (*DepthRangef)(float,float)=nullptr;
    void (*BlendFuncSeparate)(Id,Id,Id,Id)=nullptr;
    void (*BlendEquationSeparate)(Id,Id)=nullptr;
    void (*BlendColor)(float,float,float,float)=nullptr;
    void (*CullFace)(Id)=nullptr;
    void (*FrontFace)(Id)=nullptr;
    void (*StencilMaskSeparate)(Id,Id)=nullptr;
    void (*StencilOpSeparate)(Id,Id,Id,Id)=nullptr;
    void (*StencilFuncSeparate)(Id,Id,int,Id)=nullptr;
    void (*Flush)()=nullptr;
    void (*Finish)()=nullptr;
    void (*PixelStorei)(Id,int)=nullptr;
    void (*GenTextures)(int,Id*)=nullptr;
    void (*DeleteTextures)(int,const Id*)=nullptr;
    void (*BindTexture)(Id,Id)=nullptr;
    void (*ActiveTexture)(Id)=nullptr;
    void (*TexParameteri)(Id,Id,int)=nullptr;
    void (*TexImage2D)(Id,int,int,int,int,int,Id,Id,const void*)=nullptr;
    void (*TexSubImage2D)(Id,int,int,int,int,int,Id,Id,const void*)=nullptr;
    void (*GenerateMipmap)(Id)=nullptr;
    void (*GenFramebuffers)(int,Id*)=nullptr;
    void (*DeleteFramebuffers)(int,const Id*)=nullptr;
    void (*BindFramebuffer)(Id,Id)=nullptr;
    void (*FramebufferTexture2D)(Id,Id,Id,Id,int)=nullptr;
    Id (*CheckFramebufferStatus)(Id)=nullptr;
    void (*BlitFramebuffer)(int,int,int,int,int,int,int,int,Id,Id)=nullptr;
    void (*ReadPixels)(int,int,int,int,Id,Id,void*)=nullptr;
    void (*GenBuffers)(int,Id*)=nullptr;
    void (*DeleteBuffers)(int,const Id*)=nullptr;
    void (*BindBuffer)(Id,Id)=nullptr;
    void (*BufferData)(Id,ptrdiff_t,const void*,Id)=nullptr;
    void (*BufferSubData)(Id,ptrdiff_t,ptrdiff_t,const void*)=nullptr;
    void (*EnableVertexAttribArray)(Id)=nullptr;
    void (*DisableVertexAttribArray)(Id)=nullptr;
    void (*VertexAttribPointer)(Id,int,Id,u8,int,const void*)=nullptr;
    void (*VertexAttrib4fv)(Id,const float*)=nullptr;
    void (*DrawArrays)(Id,int,int)=nullptr;
    void (*DrawElements)(Id,int,Id,const void*)=nullptr;
    Id (*CreateProgram)()=nullptr;
    Id (*CreateShader)(Id)=nullptr;
    void (*ShaderSource)(Id,int,const char* const*,const int*)=nullptr;
    void (*CompileShader)(Id)=nullptr;
    void (*GetShaderiv)(Id,Id,int*)=nullptr;
    void (*GetShaderInfoLog)(Id,int,int*,char*)=nullptr;
    void (*AttachShader)(Id,Id)=nullptr;
    void (*LinkProgram)(Id)=nullptr;
    void (*GetProgramiv)(Id,Id,int*)=nullptr;
    void (*GetProgramInfoLog)(Id,int,int*,char*)=nullptr;
    void (*UseProgram)(Id)=nullptr;
    void (*DeleteShader)(Id)=nullptr;
    void (*DeleteProgram)(Id)=nullptr;
    int (*GetUniformLocation)(Id,const char*)=nullptr;
    void (*Uniform1i)(int,int)=nullptr;
    void (*Uniform1f)(int,float)=nullptr;
    void (*Uniform4fv)(int,int,const float*)=nullptr;
};
} // namespace layer::gfx
