#include "pipeline.h"
#include <algorithm>
#include <exception>
#include <condition_variable>
#include <mutex>
#include <thread>
#if defined(__ANDROID__)
#include <unistd.h>
#endif

namespace layer::gfx {
void Scene::capabilities(u8* out){
    // VirGL capset 1. Only the formats accepted by the data path appear
    // here. The four masks each cover 512 format codes.
    std::fill_n(out,capBytes,0);
    auto bit=[&](unsigned group,u32 f){out[4+64*group+f/8]|=u8(1<<(f&7));};
    put32(out,1);
    for(u32 f:{1,2,67,134}){bit(0,f);bit(1,f);}
    for(u32 f:{64,65})bit(0,f);
    for(u32 f:{16,19,21}){bit(0,f);bit(2,f);}
    for(u32 f:{28,29,30,31,60,61,62,63,64,65,66,67})bit(3,f);
    put32(out+65*4,1u<<7);  // separate RGB and alpha equations
    put32(out+66*4,120);    // baseline shading language
    put32(out+67*4,1);
    put32(out+70*4,1);      // one color buffer
    put32(out+71*4,1);
    put32(out+72*4,0x7f);   // points, lines, triangles
    put32(out+75*4,1);
}

struct Scene::Owner {
    using Request=std::function<void(Pipeline&)>;
    std::mutex mutex;
    std::condition_variable wake,finished;
    Request* loan=nullptr;
    std::array<std::shared_ptr<Work>,Scene::depth> queue;
    unsigned head=0,count=0;
    int tid=0;
    std::exception_ptr exception;
    bool running=false,quit=false,ok=false;
    std::string renderer,message;
    Statistics stats;
#ifdef LAYER_PROFILE
    u64 handoffNs=0;
#endif
    Pipeline* active=nullptr; // Only accessed on the EGL thread.
    std::thread worker;

    Owner():worker([this]{work();}){
        std::unique_lock lock(mutex);
        finished.wait(lock,[&]{return running || exception;});
        if(exception){
            lock.unlock();
            worker.join();
            std::rethrow_exception(exception);
        }
    }
    ~Owner(){
        {
            std::lock_guard lock(mutex);
            quit=true;
        }
        wake.notify_one();
        worker.join();
    }
    template<class Job> bool execute(Job&& request){
        try{
            request(*active);
            return true;
        }catch(const std::exception& e){
            ++active->stats.errors;
            std::lock_guard guard(mutex);
            message=e.what();
            if(active->trace && active->stats.errors<150)
                std::fprintf(stderr,"Layer 3D: %s\n",message.c_str());
            return false;
        }
    }
    void work() noexcept{
        try{
            Pipeline pipeline;
            active=&pipeline;
            std::unique_lock lock(mutex);
#if defined(__ANDROID__)
            tid=gettid();
#endif
            renderer=pipeline.gl.name;
            running=true;
            finished.notify_one();
            for(;;){
                wake.wait(lock,[&]{return loan || count || quit;});
                if(count){
                    auto work=std::move(queue[head]);
                    head=(head+1)%queue.size();
                    --count;
                    lock.unlock();
                    ++pipeline.stats.queued;
#ifdef LAYER_PROFILE
                    const auto start=profile::now();
#endif
                    work->ok=execute([&](Pipeline& p){
                        if(work->upload){
                            Segment src{0,u32(work->data.size())};
                            p.transfer(work->id,work->box,{&src,1},work->data,true);
                        }else p.submit(work->id,work->data);
                    });
#ifdef LAYER_PROFILE
                    auto duration=profile::now()-start;
                    pipeline.stats.render.asyncNs+=duration;
                    pipeline.stats.render.jobNs+=duration;
#endif
                    lock.lock();
                    stats=pipeline.stats;
                    work->done.store(true,std::memory_order_release);
                    finished.notify_all();
                    continue;
                }
                if(quit)return;
                auto* current=loan;
                lock.unlock();
                ++pipeline.stats.handoffs;
#ifdef LAYER_PROFILE
                const auto start=profile::now();
#endif
                ok=execute(*current);
#ifdef LAYER_PROFILE
                pipeline.stats.render.jobNs+=profile::now()-start;
#endif
                lock.lock();
                stats=pipeline.stats;
                loan=nullptr;
                finished.notify_one();
            }
        }catch(...){
            std::lock_guard guard(mutex);
            exception=std::current_exception();
            finished.notify_one();
        }
    }
    bool call(Request job){
        // A control-queue drain is already running on the only EGL owner.
        // Do not enqueue a request to ourselves or overwrite the outer loan.
        if(std::this_thread::get_id()==worker.get_id())return execute(job);
#ifdef LAYER_PROFILE
        const auto start=profile::now();
#endif
        std::unique_lock lock(mutex);
        if(exception)std::rethrow_exception(exception);
        loan=&job;
        wake.notify_one();
        finished.wait(lock,[&]{return !loan || exception;});
#ifdef LAYER_PROFILE
        handoffNs+=profile::now()-start;
#endif
        if(exception)std::rethrow_exception(exception);
        return ok;
    }
};

Scene::Scene():owner(std::make_unique<Owner>()){}
Scene::~Scene()=default;
int Scene::threadId()const{return owner->tid;}
void Scene::enqueue(const std::shared_ptr<Work>& work){
    std::lock_guard lock(owner->mutex);
    if(owner->exception)std::rethrow_exception(owner->exception);
    ensure(owner->count<depth && !owner->loan,"3D queue overflow");
    owner->queue[(owner->head+owner->count++)%depth]=work;
    owner->wake.notify_one();
}
void Scene::wait(const Work& work){
    std::unique_lock lock(owner->mutex);
    owner->finished.wait(lock,[&]{return work.done.load(std::memory_order_acquire) || owner->exception;});
    if(owner->exception)std::rethrow_exception(owner->exception);
}
void Scene::drain(const std::function<void()>& requests){
    std::exception_ptr failed;
    owner->call([&](Pipeline&){
        // Queue processing errors, unlike per-request GL failures, belong
        // to the bus caller. Preserve their original exception and type.
        try{requests();}catch(...){failed=std::current_exception();}
    });
    if(failed)std::rethrow_exception(failed);
}
void Scene::reset(){owner->call([](Pipeline& p){p.reset();});}
bool Scene::create(const u8* params){return owner->call([&](Pipeline& p){p.create(params);});}
void Scene::release(u32 id){owner->call([&](Pipeline& p){p.release(id);});}
bool Scene::context(u32 id,bool create){
    return owner->call([&](Pipeline& p){p.context(id,create);});
}
bool Scene::reference(u32 id,u32 resource,bool add){
    return owner->call([&](Pipeline& p){p.reference(id,resource,add);});
}
bool Scene::transfer(u32 id,const Upload& rect,std::span<const Segment> pages,
                    std::span<u8> mem,bool toHost){
    return owner->call([&](Pipeline& p){p.transfer(id,rect,pages,mem,toHost);});
}
bool Scene::scan(u32 id,Bytes& pixels,u32 x,u32 y,u32 width,u32 height){
    return owner->call([&](Pipeline& p){p.scan(id,pixels,x,y,width,height);});
}
bool Scene::window(void* nativeWindow){
    bool ready=false;
    return owner->call([&](Pipeline& p){ready=p.gl.attach(nativeWindow);}) && ready;
}
bool Scene::display(u32 id,u32 x,u32 y,u32 w,u32 h){
    bool sent=false;
    return owner->call([&](Pipeline& p){
#ifdef LAYER_PROFILE
        profile::Timer display{p.stats.render.displayNs};
        ++p.stats.render.displays;
#endif
        auto& image=p.find(id);
        ensure(image.color() && image.valid({x,y,0,w,h,1,0,0,0,0}),"scanout bounds");
        auto& gl=p.gl;
        int width=0,height=0;
        if(!gl.extent(width,height))return;
        p.storage(image);
        gl.BindFramebuffer(0x8ca9,0);
        p.drawBound=false;
        p.attachRead(image.texture,0);
        gl.Disable(0x0c11);
        gl.BlitFramebuffer(x,y,x+w,y+h,0,0,width,height,0x4000,0x2600);
        p.check("direct presentation");
        sent=gl.swap();
    }) && sent;
}
bool Scene::submit(u32 id,std::span<const u8> packet){
    return owner->call([&](Pipeline& p){p.submit(id,packet);});
}
Statistics Scene::stats()const{
    std::lock_guard lock(owner->mutex);
    auto snapshot=owner->stats;
#ifdef LAYER_PROFILE
    snapshot.render.handoffNs=owner->handoffNs;
#endif
    return snapshot;
}
std::string Scene::message()const{std::lock_guard lock(owner->mutex);return owner->message;}
const std::string& Scene::device()const{return owner->renderer;}
} // namespace layer::gfx
