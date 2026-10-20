// DirectShow movie playback emulation (CLSID_FilterGraph): IGraphBuilder,
// IMediaControl, IMediaEvent(Ex), IMediaSeeking and IVideoWindow over one
// shared graph. MPEG-1 system streams are decoded with pl_mpeg. Real
// DirectShow renders on its own threads; here the guest's own polling (every
// method call, notably the per-frame IMediaEvent::GetEvent) advances decoding
// to wall-clock time and presents the newest frame into the IVideoWindow
// rectangle. Unimplemented methods stop with interface:slot.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#define PL_MPEG_IMPLEMENTATION
#include "pl_mpeg.h"
#include "winrecomp/directdraw.hpp"
#include "winrecomp/process.hpp"
#include "winrecomp/audio.hpp"
#include <chrono>
#include <cstdio>
#include <functional>
#include <map>
#include <vector>
namespace wr {
namespace {
enum class Face:unsigned {graph=0,control=1,event=2,seeking=3,video=4,count=5};
constexpr unsigned slots(Face f){switch(f){case Face::graph:return 18;case Face::control:return 16;case Face::event:return 16;case Face::seeking:return 20;default:return 44;}}
const char* face_name(Face f){switch(f){case Face::graph:return "IGraphBuilder";case Face::control:return "IMediaControl";case Face::event:return "IMediaEvent";case Face::seeking:return "IMediaSeeking";default:return "IVideoWindow";}}
constexpr U32 S_OK_=0,E_NOINTERFACE_=0x80004002u,E_ABORT_=0x80004004u,VFW_E_NOT_FOUND=0x80040216u,REGDB_E_CLASSNOTREG_=0x80040154u;
struct MovieGraph {
    std::array<U32,unsigned(Face::count)> faces{};U32 refs{1};
    plm_t* plm{};std::vector<std::uint32_t> frame;unsigned width{},height{};bool have_frame{};
    enum State{stopped=0,paused=1,running=2} state{stopped};
    double position{};std::chrono::steady_clock::time_point last{};bool complete_sent{};
    U32 owner{};int x{},y{},w{},h{};bool visible{true};
    Process* process{};U32 stream{};   // soundtrack stream in the audio mixer
    void close_audio(){if(stream && process)audio_close_stream(*process,stream);stream=0;}
    ~MovieGraph(){close_audio();if(plm)plm_destroy(plm);}
};
std::map<U32,std::shared_ptr<MovieGraph>> objects;   // interface object -> graph
std::map<Face,U32> vtables;
U32 arg(Process& p,unsigned n){return p.argument(n);}
[[noreturn]] void stop(Process& p,const std::string& why){throw GuestFault(FaultKind::unsupported,p.cpu.eip,"DirectShow emulation: "+why);}
MovieGraph& graph(Process& p,U32 at){auto it=objects.find(at);if(it==objects.end())stop(p,"unknown interface object "+hex(at));return *it->second;}
std::string name(Face f,unsigned slot){return std::string("DShow.")+face_name(f)+"."+std::to_string(slot);}
U32 vtable(Process& p,Face f){
    if(auto it=vtables.find(f);it!=vtables.end())return it->second;
    const U32 table=p.allocate_small(slots(f)*4);
    for(unsigned s=0;s<slots(f);++s)p.memory.store(table+s*4,p.resolve("quartz.dll",name(f,s)),32);
    vtables[f]=table;return table;
}
bool iid_is(Process& p,U32 at,U32 first,std::uint16_t second){return p.memory.load(at,32)==first && p.memory.load(at+4,16)==second;}
// Maps an IID to an interface of the filter graph.
bool face_for(Process& p,U32 iid,Face& out){
    if(iid_is(p,iid,0x56a868a9u,0x0ad4) || iid_is(p,iid,0x56a8689fu,0x0ad4) || iid_is(p,iid,0,0)){out=Face::graph;return true;}   // IGraphBuilder, IFilterGraph, IUnknown
    if(iid_is(p,iid,0x56a868b1u,0x0ad4)){out=Face::control;return true;}
    if(iid_is(p,iid,0x56a868b6u,0x0ad4) || iid_is(p,iid,0x56a868c0u,0x0ad4)){out=Face::event;return true;}             // IMediaEvent, IMediaEventEx
    if(iid_is(p,iid,0x36b73880u,0xc2c8)){out=Face::seeking;return true;}
    if(iid_is(p,iid,0x56a868b4u,0x0ad4)){out=Face::video;return true;}
    return false;
}
U32 face_object(Process& p,const std::shared_ptr<MovieGraph>& g,Face f){
    auto& slot=g->faces[unsigned(f)];
    if(!slot){slot=p.allocate_small(8);p.memory.store(slot,vtable(p,f),32);p.memory.store(slot+4,unsigned(f),32);objects[slot]=g;}
    return slot;
}
void on_video(plm_t*,plm_frame_t* frame,void* user){
    auto& g=*static_cast<MovieGraph*>(user);
    g.width=frame->width;g.height=frame->height;g.frame.resize(std::size_t(g.width)*g.height);
    plm_frame_to_bgra(frame,reinterpret_cast<std::uint8_t*>(g.frame.data()),int(g.width*4));g.have_frame=true;
}
void on_audio(plm_t*,plm_samples_t* samples,void* user){
    auto& g=*static_cast<MovieGraph*>(user);
    if(g.stream && g.process)audio_push_stream(*g.process,g.stream,samples->interleaved,samples->count);
}
// Advance playback to wall-clock time and present the newest frame.
void pump(Process& p,MovieGraph& g){
    if(!g.plm || g.state!=MovieGraph::running)return;
    const auto now=std::chrono::steady_clock::now();double dt=std::chrono::duration<double>(now-g.last).count();g.last=now;
    if(dt>0.25)dt=0.25;   // a stalled guest must not fast-forward through the movie
    g.have_frame=false;plm_decode(g.plm,dt);g.position+=dt;
    if(g.have_frame && g.owner && g.visible){
        const int w=g.w?g.w:int(g.width),h=g.h?g.h:int(g.height);
        host_present(p,g.owner,g.x,g.y,w,h,g.frame.data(),g.width,g.height);
    }
}
bool ended(MovieGraph& g){return !g.plm || plm_has_ended(g.plm);}
}

void install_dshow(Process& p){
    p.register_api("ole32.dll","CoCreateInstance",5,[](Process& q){
        const U32 clsid=arg(q,0),outer=arg(q,1),iid=arg(q,3),out=arg(q,4);
        if(out)q.memory.store(out,0,32);
        if(!iid_is(q,clsid,0xe436ebb3u,0x524f))return REGDB_E_CLASSNOTREG_;
        if(outer)stop(q,"aggregated filter graph");
        Face f;if(!face_for(q,iid,f))return E_NOINTERFACE_;
        auto g=std::make_shared<MovieGraph>();q.memory.store(out,face_object(q,g,f),32);return S_OK_;});
    std::map<std::pair<Face,unsigned>,std::pair<unsigned,std::function<U32(Process&)>>> methods;
    auto method=[&](Face f,unsigned slot,unsigned args,std::function<U32(Process&)> fn){methods[{f,slot}]={args,std::move(fn)};};
    for(unsigned fi=0;fi<unsigned(Face::count);++fi){
        const Face f=Face(fi);
        method(f,0,3,[](Process& q){auto g=objects.at(arg(q,0));Face want;if(!face_for(q,arg(q,1),want)){q.memory.store(arg(q,2),0,32);return E_NOINTERFACE_;}++g->refs;q.memory.store(arg(q,2),face_object(q,g,want),32);return S_OK_;});
        method(f,1,1,[](Process& q){return ++graph(q,arg(q,0)).refs;});
        method(f,2,1,[](Process& q){auto& g=graph(q,arg(q,0));if(g.refs)--g.refs;if(!g.refs && g.plm){g.close_audio();plm_destroy(g.plm);g.plm=nullptr;}return g.refs;});
    }
    // IGraphBuilder::RenderFile(LPCWSTR file, LPCWSTR playlist)
    method(Face::graph,13,3,[](Process& q){
        auto& g=graph(q,arg(q,0));const auto wide=q.read_wstring(arg(q,1),1024);
        std::string narrow;for(auto ch:wide){if(ch>0x7f)stop(q,"non-ASCII movie path");narrow+=char(ch);}
        std::filesystem::path path;try{path=guest_file_path(q,narrow);}catch(const GuestFault&){return VFW_E_NOT_FOUND;}
#ifdef _WIN32
        std::FILE* f=_wfopen(path.c_str(),L"rb");
#else
        std::FILE* f=std::fopen(path.c_str(),"rb");
#endif
        if(!f)return VFW_E_NOT_FOUND;
        if(std::getenv("WINRECOMP_TRACE_MOVIE"))std::fprintf(stderr,"[movie] RenderFile %s\n",path.string().c_str());
        g.close_audio();if(g.plm)plm_destroy(g.plm);g.plm=plm_create_with_file(f,1);if(!g.plm)return VFW_E_NOT_FOUND;
        g.process=&q;
        if(plm_get_num_audio_streams(g.plm)>0){plm_set_audio_enabled(g.plm,1);plm_set_audio_stream(g.plm,0);plm_set_audio_lead_time(g.plm,0.15);plm_set_audio_decode_callback(g.plm,on_audio,&g);g.stream=audio_open_stream(q,unsigned(plm_get_samplerate(g.plm)));}
        else plm_set_audio_enabled(g.plm,0);plm_set_loop(g.plm,0);plm_set_video_decode_callback(g.plm,on_video,&g);
        g.width=unsigned(plm_get_width(g.plm));g.height=unsigned(plm_get_height(g.plm));g.position=0;g.complete_sent=false;g.state=MovieGraph::stopped;
        return S_OK_;});
    // IMediaControl: Run(7) Pause(8) Stop(9) GetState(10) StopWhenReady(15)
    method(Face::control,7,1,[](Process& q){auto& g=graph(q,arg(q,0));g.state=MovieGraph::running;g.last=std::chrono::steady_clock::now();return S_OK_;});
    method(Face::control,8,1,[](Process& q){graph(q,arg(q,0)).state=MovieGraph::paused;return S_OK_;});
    method(Face::control,9,1,[](Process& q){auto& g=graph(q,arg(q,0));g.state=MovieGraph::stopped;if(g.stream)audio_close_stream(q,g.stream),g.stream=audio_open_stream(q,g.plm?unsigned(plm_get_samplerate(g.plm)):44100);return S_OK_;});
    method(Face::control,15,1,[](Process& q){graph(q,arg(q,0)).state=MovieGraph::stopped;return S_OK_;});
    method(Face::control,10,3,[](Process& q){auto& g=graph(q,arg(q,0));pump(q,g);if(g.state==MovieGraph::running && ended(g))g.state=MovieGraph::stopped;q.memory.store(arg(q,2),U32(g.state),32);return S_OK_;});
    // IMediaEvent: GetEvent(8) FreeEventParams(12); IMediaEventEx SetNotifyWindow(13) SetNotifyFlags(14)
    method(Face::event,8,5,[](Process& q){
        auto& g=graph(q,arg(q,0));pump(q,g);
        if(g.state==MovieGraph::running && ended(g) && !g.complete_sent){g.complete_sent=true;q.memory.store(arg(q,1),1,32);q.memory.store(arg(q,2),0,32);q.memory.store(arg(q,3),0,32);return S_OK_;}  // EC_COMPLETE
        // No event: like quartz, clear the outputs (callers may preset the code to EC_COMPLETE).
        for(unsigned i=1;i<=3;++i)if(arg(q,i))q.memory.store(arg(q,i),0,32);
        return E_ABORT_;});
    method(Face::event,12,4,[](Process&){return S_OK_;});
    method(Face::event,13,4,[](Process&){return S_OK_;});
    method(Face::event,14,2,[](Process&){return S_OK_;});
    // IMediaSeeking: SetTimeFormat(9) GetDuration(10) GetCurrentPosition(12) SetPositions(14) GetAvailable(16)
    auto store64=[](Process& q,U32 at,std::int64_t v){if(!at)return;q.memory.store(at,U32(v),32);q.memory.store(at+4,U32(std::uint64_t(v)>>32),32);};
    auto units=[](double seconds){return std::int64_t(seconds*1e7);};
    method(Face::seeking,9,2,[](Process&){return S_OK_;});
    method(Face::seeking,10,2,[store64,units](Process& q){auto& g=graph(q,arg(q,0));store64(q,arg(q,1),g.plm?units(plm_get_duration(g.plm)):0);return S_OK_;});
    method(Face::seeking,12,2,[store64,units](Process& q){store64(q,arg(q,1),units(graph(q,arg(q,0)).position));return S_OK_;});
    method(Face::seeking,16,3,[store64,units](Process& q){auto& g=graph(q,arg(q,0));store64(q,arg(q,1),0);store64(q,arg(q,2),g.plm?units(plm_get_duration(g.plm)):0);return S_OK_;});
    method(Face::seeking,14,5,[](Process& q){
        auto& g=graph(q,arg(q,0));if(!g.plm || !arg(q,1) || (arg(q,2)&3u)!=1u)return S_OK_;   // only absolute current-position seeks
        const auto lo=q.memory.load(arg(q,1),32),hi=q.memory.load(arg(q,1)+4,32);const double t=double(std::int64_t(std::uint64_t(lo)|(std::uint64_t(hi)<<32)))/1e7;
        plm_seek(g.plm,t,0);g.position=t;g.complete_sent=false;return S_OK_;});
    // IVideoWindow: put_WindowStyle(9) put_Visible(17) put_Owner(29) put_MessageDrain(34) SetWindowPosition(39) put_AutoShow(?)
    method(Face::video,9,2,[](Process&){return S_OK_;});
    method(Face::video,17,2,[](Process& q){graph(q,arg(q,0)).visible=arg(q,1)!=0;return S_OK_;});
    method(Face::video,29,2,[](Process& q){graph(q,arg(q,0)).owner=arg(q,1);return S_OK_;});
    method(Face::video,34,2,[](Process&){return S_OK_;});
    method(Face::video,39,5,[](Process& q){auto& g=graph(q,arg(q,0));g.x=int(arg(q,1));g.y=int(arg(q,2));g.w=int(arg(q,3));g.h=int(arg(q,4));return S_OK_;});
    for(unsigned fi=0;fi<unsigned(Face::count);++fi)for(unsigned s=0;s<slots(Face(fi));++s){
        const Face f=Face(fi);auto it=methods.find({f,s});
        if(it==methods.end())p.register_api("quartz.dll",name(f,s),1,[f,s](Process& q)->U32{stop(q,std::string("unimplemented ")+face_name(f)+" method slot "+std::to_string(s));});
        else p.register_api("quartz.dll",name(f,s),it->second.first,[f,s,fn=it->second.second](Process& q){const U32 ret=q.memory.load(q.cpu.r[ESP],32);const U32 r=fn(q);
            static const bool trace=std::getenv("WINRECOMP_TRACE_MOVIE")!=nullptr;
            // GetState is polled every frame: report only state changes. GetEvent's E_ABORT (no event) is noise.
            static U32 last_state=99;
            if(trace && f==Face::control && s==10){const U32 st=q.memory.load(q.argument(2),32);if(st!=last_state)std::fprintf(stderr,"[movie] GetState -> %u (hr %08x)\n",st,r);last_state=st;}
            else if(trace && !(f==Face::event && s==8 && r==0x80004004u))std::fprintf(stderr,"[movie] %s.%u -> %08x (from %08x)\n",face_name(f),s,r,ret);
            return r;});
    }
}
}
