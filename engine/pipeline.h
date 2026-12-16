#pragma once
#include "scene.h"
#include "gles.h"
#include <map>
#include <optional>
#include <string_view>

namespace layer::gfx {
using View=std::string_view;
using Words=std::span<const u32>;

struct Level {
    u32 w,h;
    size_t offset;
};
struct ImageData {
    Id texture=0;
    Id buffer=0;
    // Sampler state is attached to this GLES texture, not to the guest view.
    u32 sampler=0,swizzle=0;
    bool configured=false;
    size_t dirtyBegin=0,dirtyEnd=0;
    // The range was computed from this resource's actual index bytes.
    // Discard it on any write, including copies and partial DMA.
    struct IndexRange {
        size_t start=0;
        u32 width=0,count=0,low=0,high=0;
    } indices;
    void dirty(size_t offset,size_t length);
    u32 target=0, format=0, flags=0, bpp=0;
    bool changed=false;
    u32 rendered=0; // GPU-dirty mip levels
    // Half-open bounds. Only pixels written by GLES can be stale in pixels.
    struct Rect {
        u32 x=0,y=0,right=0,bottom=0;
        bool empty() const {return x>=right || y>=bottom;}
        bool contains(Rect r) const {
            return x<=r.x && y<=r.y && right>=r.right && bottom>=r.bottom;
        }
    };
    struct Damage {
        Rect pending,downloaded;
        unsigned smallReads=0;
    };
    std::array<Damage,13> damage{};
    void renderedArea(unsigned level,Rect rect);
    std::vector<Level> levels;
    Bytes pixels;
    bool color()const;
    bool depth()const;
    bool valid(const Upload& rect)const;
    size_t rowBytes(unsigned level) const {return size_t(levels[level].w)*bpp;}
};

// Only validated, bounded TGSI instructions are used to construct shader
// expressions. The translator never inserts arbitrary guest strings into GLSL.
struct Shader {
    std::string glsl;
    unsigned constants=0,samplers=0,attributes=0,instructions=0;
};
Shader translateShader(View text,bool fragment);

struct Object {
    std::vector<u32> words;
    std::string source;
    Shader shader;
    Id native=0;
};

struct Layout {
    u32 position=0,stride=0,id=0;
};
struct Stage {
    u32 program=0;
    std::array<u32,16> samplers{},views{};
    std::vector<float> uniforms;
};
struct Program {
    Id id;
    int view,vertex,fragment;
};
struct Batch {
    Batch()=default;
    Batch(const Batch&)=delete;
    Batch& operator=(const Batch&)=delete;
    // Arbitrary 32-bit guest handles must not size a vector or turn hash
    // collisions into linear scans. Keep a small cache of stable map nodes.
    using Objects=std::map<u64,Object>;
    Objects objects;
    std::array<Objects::value_type*,32> recent{};
    auto& cached(unsigned type,u32 id){return recent[(id+type*7)%recent.size()];}
    std::array<u32,11> state{};
    std::array<Layout,16> vertices{};
    Layout indices;
    std::array<Stage,2> stages{};
    std::array<float,6> viewport{};
    std::array<float,4> blend{};
    std::array<u32,4> clip{};
    u32 color=0,depth=0,stencil=0;
    bool clipped=false;
    std::map<u64,Program> programs;
    Object& lookup(unsigned type,u32 id);
};
struct Context {
    // Pipeline::images nodes are stable; release removes every reference
    // before erasing the node. Access needs only one lookup, not two.
    std::map<u32,ImageData*> resources;
    std::map<u32,Batch> sessions;
    u32 active=0;
};
struct Pipeline {
    Gl gl;
    Statistics stats;
    unsigned objectCount=0,shaderCount=0,programCount=0,sessions=0;
    std::map<u32,ImageData> images;
    std::map<u32,Context> contexts;
    static constexpr size_t capacity=192u<<20;
    static constexpr size_t bufferLimit=48u<<20;
    size_t resident=0;
    size_t allocated=0;
    Id frame=0,readFrame=0,stream=0;
    // These describe the private EGL context, not a guest batch. A buffer
    // binding and the buffer captured by a vertex pointer are distinct.
    Id attachedColor=0,attachedDepth=0,readColor=0;
    bool drawBound=false,readBound=false;
    Id activeProgram=0;
    unsigned activeUnit=16;
    std::array<Id,16> boundTextures{};
    u32 drawLevel=0,readLevel=0;
    std::optional<Id> arrayBinding=0,indexBinding=0;
    struct AttributeBinding {
        Id buffer=0,type=0;
        unsigned components=0,stride=0;
        uintptr_t offset=0;
        bool operator==(const AttributeBinding&)const=default;
    };
    std::array<AttributeBinding,16> attributes{};
    unsigned enabledAttributes=0;
    bool pendingGpu=false;
    std::vector<u32> snapshot;
    Bytes scratch;
    std::vector<float> vertices;
    bool trace=false;
    unsigned budget=0;
    size_t traffic=0;
    void account(size_t bytes);
    Pipeline();
    ~Pipeline();
    void reset();
    void create(const u8* params);
    void release(u32 id);
    void context(u32 id,bool create);
    void reference(u32 id,u32 resource,bool add);
    void transfer(u32 id,const Upload&,std::span<const Segment>,std::span<u8>,bool toHost);
    void scan(u32 id,Bytes& pixels,u32 x,u32 y,u32 width,u32 height);
    void submit(u32 context,std::span<const u8>);
    void command(Context& ctx,unsigned op,unsigned type,Words p);
    void setObject(Context& ctx,Batch& b,unsigned type,Words words);
    void discard(Batch& b);
    void remove(Batch& b,u32 type,u32 id);
    ImageData& find(u32 id);
    ImageData& access(const Context& ctx,u32 id);
    void inlineWrite(ImageData&,const Upload&,std::span<const u8> src);
    void bindImage(unsigned unit,Id texture);
    void texture(ImageData&,unsigned unit=15);
    void useProgram(Id program);
    void deleteProgram(Id program);
    void storage(ImageData&);
    void bind(Id target,Id object);
    void bindBuffer(ImageData& data,Id target);
    void freeBuffer(Id object);
    void freeStorage(ImageData& image);
    void edited(ImageData&,const Upload&);
    void download(ImageData&,const Upload&);
    void check(View step);
    void attachDraw(Id color,u32 level,Id depth);
    void attachRead(Id color,u32 level);
    void target(Context& ctx,Batch& b);
    void clear(Context& ctx,Batch& b,Words p);
    void draw(Context& ctx,Batch& b,Words p);
    void blit(Context& ctx,Words p,bool copy);
    void bindTexture(Context& ctx,Batch& b,unsigned unit);
    Program link(Batch& b);
};
inline void ensure(bool ok,View reason){
    if(!ok)throw Error(std::string(reason));
}
} // namespace layer::gfx
