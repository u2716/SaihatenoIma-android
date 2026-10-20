// Guest threads. Each guest thread runs on its own host thread, but only the
// holder of one global lock executes guest code; the lock changes hands only
// inside blocking calls (Sleep, waits, contended critical sections). Process::cpu
// always holds the running thread's context: a thread saves it (with its
// TLS values, last error and callback depth) before releasing the lock and
// restores it after reacquiring. Until the first thread is created every
// switch point is a no-op, so single-threaded programs run as before.
#include "winrecomp/process.hpp"
#include "winrecomp/win32_state.hpp"
#include "winrecomp/audio.hpp"
#include "winrecomp/directdraw.hpp"
#include <array>
#include <chrono>
#include <span>
#include <vector>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
namespace wr {
int guest_event_poll(Process& p,U32 handle,bool consume);   // crt.cpp
namespace {
constexpr U32 THREAD_HANDLE_BASE=0xc9000000u, STACK_SIZE=0x100000u, WAIT_TIMEOUT_=0x102u, WAIT_FAILED_=0xffffffffu;
struct ThreadExit { U32 code; };
struct GuestThread {
    U32 id{},handle{};Cpu cpu{};U32 last_error{};unsigned depth{};std::map<U32,U32> tls;
    bool finished{},suspended{};U32 exit_code{0x103};   // STILL_ACTIVE
};
struct Scheduler {
    std::mutex gil;bool active{};
    std::map<U32,std::shared_ptr<GuestThread>> threads;   // by handle
    std::shared_ptr<GuestThread> main;U32 next_id{2};
    std::exception_ptr fault;
    std::map<U32,U32> cs_owner;   // critical section -> owning thread id
};
// Never destroyed: detached host threads may still be blocked on the lock at exit.
Scheduler& sched(){static auto* s=new Scheduler;return *s;}
thread_local GuestThread* current=nullptr;
U32 arg(Process& p,unsigned n){return p.argument(n);}
U32 current_id(){return current?current->id:1u;}
void save(Process& p){auto* t=current;t->cpu=p.cpu;t->last_error=p.last_error;t->depth=p.state().callback_depth;t->tls=p.state().tls;}
void restore(Process& p){auto* t=current;p.cpu=t->cpu;p.last_error=t->last_error;p.state().callback_depth=t->depth;p.state().tls=t->tls;}
void check_fault(){auto& s=sched();if(s.fault && current==s.main.get()){auto f=s.fault;s.fault=nullptr;std::rethrow_exception(f);}}
// Releases the guest for `ms` milliseconds of host time (0 = just let others run).
void pause(Process& p,U32 ms){
    auto& s=sched();
    if(!s.active){if(ms)std::this_thread::sleep_for(std::chrono::milliseconds(ms));return;}
    save(p);s.gil.unlock();
    if(ms)std::this_thread::sleep_for(std::chrono::milliseconds(ms));else std::this_thread::yield();
    s.gil.lock();restore(p);check_fault();
}
GuestThread* thread_of(U32 handle){auto& s=sched();auto it=s.threads.find(handle);return it==s.threads.end()?nullptr:it->second.get();}
// -1: unknown handle; 0: not signaled; 1: signaled (consumed for auto-reset events).
int poll(Process& p,U32 h,bool consume){
    if(auto* t=thread_of(h))return t->finished?1:0;
    if(h==0xfffffffeu)return 0;
    return guest_event_poll(p,h,consume);
}
void activate(){
    auto& s=sched();if(s.active)return;
    s.main=std::make_shared<GuestThread>();s.main->id=1;current=s.main.get();
    s.gil.lock();s.active=true;
}
void run_thread(Process* p,std::shared_ptr<GuestThread> t,U32 start,U32 param){
    auto& s=sched();current=t.get();
    s.gil.lock();restore(*p);
    while(t->suspended){pause(*p,1);}
    U32 code=0;
    try{const std::array<U32,1> a{param};code=p->callback(start,a,true);}
    catch(const ThreadExit& e){code=e.code;}
    catch(...){s.fault=std::current_exception();}
    t->exit_code=code;t->finished=true;
    s.gil.unlock();
}
U32 create(Process& p,U32 start,U32 param,bool suspended,U32 id_out){
    auto& s=sched();activate();
    auto t=std::make_shared<GuestThread>();t->id=s.next_id++;t->handle=THREAD_HANDLE_BASE+t->id*4;t->suspended=suspended;
    // Stack and TEB: one region, TEB in the lowest page.
    const U32 base=p.virtual_alloc(0,STACK_SIZE+4096,0x3000,4);
    if(!base)throw GuestFault(FaultKind::unsupported,p.cpu.eip,"thread stack allocation failed");
    const U32 teb=base,top=base+4096+STACK_SIZE;
    p.memory.store(teb,0xffffffffu,32);p.memory.store(teb+4,top,32);p.memory.store(teb+8,base+4096,32);
    p.memory.store(teb+0x18,teb,32);p.memory.store(teb+0x20,1,32);p.memory.store(teb+0x24,t->id,32);
    t->cpu=p.cpu;for(auto& r:t->cpu.r)r=0;t->cpu.r[ESP]=top-16;t->cpu.fs_base=teb;t->cpu.fs_valid=true;
    t->depth=0;t->tls=p.state().tls;
    if(id_out)p.memory.store(id_out,t->id,32);
    s.threads[t->handle]=t;
    std::thread(run_thread,&p,t,start,param).detach();
    return t->handle;
}
U32 wait(Process& p,std::span<const U32> handles,bool all,U32 timeout){
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(timeout==0xffffffffu?0:timeout);
    for(;;){
        for(U32 h:handles)if(poll(p,h,false)<0){p.set_error(6);return WAIT_FAILED_;}
        if(all){bool ok=true;for(U32 h:handles)ok=ok && poll(p,h,false)==1;if(ok){for(U32 h:handles)poll(p,h,true);return 0;}}
        else for(U32 n=0;n<handles.size();++n)if(poll(p,handles[n],true)==1)return n;
        if(timeout!=0xffffffffu && std::chrono::steady_clock::now()>=deadline)return WAIT_TIMEOUT_;
        if(!sched().active && timeout==0xffffffffu)throw GuestFault(FaultKind::unsupported,p.cpu.eip,"infinite wait on unsignaled handles with no other guest thread");
        pause(p,1);audio_pump(p);
    }
}
}
void install_threads(Process& p){
    p.register_api("msvcr90.dll","_beginthreadex",6,[](Process& q){   // security, stack, start, arg, flags, id*
        return create(q,arg(q,2),arg(q,3),(arg(q,4)&4)!=0,arg(q,5));},true);
    p.register_api("msvcr90.dll","_endthreadex",1,[](Process& q)->U32{if(!current || current==sched().main.get())throw GuestFault(FaultKind::unsupported,q.cpu.eip,"_endthreadex on the main thread");throw ThreadExit{arg(q,0)};},true);
    auto k=[&](const char* name,unsigned n,std::function<U32(Process&)> f){p.register_api("kernel32.dll",name,n,std::move(f));};
    k("CreateThread",6,[](Process& q){return create(q,arg(q,2),arg(q,3),(arg(q,4)&4)!=0,arg(q,5));});
    k("ExitThread",1,[](Process& q)->U32{if(!current || current==sched().main.get())throw GuestFault(FaultKind::unsupported,q.cpu.eip,"ExitThread on the main thread");throw ThreadExit{arg(q,0)};});
    k("ResumeThread",1,[](Process& q){auto* t=thread_of(arg(q,0));if(!t){q.set_error(6);return 0xffffffffu;}const U32 was=t->suspended?1:0;t->suspended=false;return was;});
    k("GetExitCodeThread",2,[](Process& q){auto* t=thread_of(arg(q,0));if(!t){q.set_error(6);return 0u;}q.memory.store(arg(q,1),t->exit_code,32);return 1u;});
    k("SetThreadPriority",2,[](Process&){return 1u;});
    k("GetThreadPriority",1,[](Process&){return 0u;});
    k("SwitchToThread",0,[](Process& q){pause(q,0);return 1u;});
    auto wrap=[&](const char* dll,const char* name,std::function<U32(Process&,const std::function<U32(Process&)>&)> f){p.wrap_api(dll,name,std::move(f));};
    wrap("kernel32.dll","GetCurrentThreadId",[](Process&,const std::function<U32(Process&)>&){return current_id();});
    wrap("kernel32.dll","Sleep",[](Process& q,const std::function<U32(Process&)>&){pause(q,std::min<U32>(arg(q,0),1000));audio_pump(q);frame_snapshot_poll();return 0u;});
    wrap("kernel32.dll","WaitForSingleObject",[](Process& q,const std::function<U32(Process&)>& prev){
        const U32 h=arg(q,0);if(poll(q,h,false)<0)return prev(q);const std::array<U32,1> one{h};return wait(q,one,false,arg(q,1));});
    wrap("kernel32.dll","WaitForMultipleObjects",[](Process& q,const std::function<U32(Process&)>&){
        const U32 n=arg(q,0);if(!n || n>64){q.set_error(87);return WAIT_FAILED_;}
        std::vector<U32> hs;for(U32 i=0;i<n;++i)hs.push_back(q.memory.load(arg(q,1)+i*4,32));return wait(q,hs,arg(q,2)!=0,arg(q,3));});
    wrap("kernel32.dll","CloseHandle",[](Process& q,const std::function<U32(Process&)>& prev){
        auto& s=sched();auto it=s.threads.find(arg(q,0));if(it==s.threads.end())return prev(q);
        if(it->second->finished)s.threads.erase(it);   // a running thread keeps its record until it ends
        return 1u;});
    wrap("kernel32.dll","EnterCriticalSection",[](Process& q,const std::function<U32(Process&)>& prev){
        auto& s=sched();const U32 at=arg(q,0);
        while(s.active){auto it=s.cs_owner.find(at);if(it==s.cs_owner.end() || it->second==current_id() || !q.state().critical_depth[at])break;pause(q,0);}
        const U32 v=prev(q);s.cs_owner[at]=current_id();return v;});
    wrap("kernel32.dll","LeaveCriticalSection",[](Process& q,const std::function<U32(Process&)>& prev){
        const U32 at=arg(q,0);const U32 v=prev(q);if(!q.state().critical_depth[at])sched().cs_owner.erase(at);return v;});
}
}
