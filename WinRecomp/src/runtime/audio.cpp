// Software DirectSound and the WINMM wave-device queries the guest makes before
// using it. Sound buffers live in guest memory (Lock hands out guest pointers);
// the guest thread mixes every playing buffer into a host AudioSink whenever
// it calls into DirectSound, timeGetTime or Sleep. Play cursors advance with
// the host's played-frame clock, so streaming code that refills behind the
// play cursor sees real-time progress. With no host device a wall clock drives
// the same cursors silently.
#include "winrecomp/audio.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <vector>
namespace wr {
void guest_signal_event(Process& p,U32 handle);   // crt.cpp
namespace {
constexpr unsigned RATE=44100, LATENCY=RATE/10, MAX_PUMP=RATE*3/10;
constexpr U32 DS_OK=0, DSERR_INVALIDPARAM=0x80070057u, E_NOINTERFACE_=0x80004002u, DSERR_BUFFERLOST=0x88780096u;
constexpr U32 DSBCAPS_PRIMARYBUFFER=1, DSBPLAY_LOOPING=1, DSBLOCK_FROMWRITECURSOR=1, DSBLOCK_ENTIREBUFFER=2;
struct Storage { U32 address{},bytes{}; };
struct Buffer {
    std::shared_ptr<Storage> storage;bool primary{};
    unsigned channels{2},bits{16},align{4},rate{RATE},base_rate{RATE};
    long volume{0},pan{0};double pos{};bool playing{},looping{};
    std::vector<std::pair<U32,U32>> notify;   // byte offset (or 0xffffffff = stop) -> guest event
    U32 refs{1};
    U32 frames() const{return storage?storage->bytes/align:0;}
};
struct Stream { unsigned rate{RATE};std::deque<float> samples;double pos{}; };
enum class Kind{sound,buffer,notify};
struct Object { Kind kind;std::shared_ptr<Buffer> buffer;U32 refs{1}; };
struct State {
    std::unique_ptr<AudioSink> sink;bool sink_tried{};
    std::chrono::steady_clock::time_point start{std::chrono::steady_clock::now()},last_pump{};
    std::uint64_t written{};
    std::map<U32,Object> objects;std::map<Kind,U32> vtables;
    std::map<U32,Stream> streams;U32 next_stream{1};
    std::vector<float> mix;std::vector<std::int16_t> out;std::vector<std::uint8_t> scratch;
};
State& state(){static State s;return s;}
U32 arg(Process& p,unsigned n){return p.argument(n);}
unsigned slot_count(Kind k){return k==Kind::sound?11:k==Kind::buffer?21:4;}
const char* kind_name(Kind k){return k==Kind::sound?"IDirectSound":k==Kind::buffer?"IDirectSoundBuffer":"IDirectSoundNotify";}
std::string method_name(Kind k,unsigned s){return std::string("SoftDS.")+kind_name(k)+"."+std::to_string(s);}
U32 make_object(Process& p,Kind k,std::shared_ptr<Buffer> b){
    auto& st=state();
    if(!st.vtables.contains(k)){const U32 t=p.allocate_small(slot_count(k)*4);for(unsigned s=0;s<slot_count(k);++s)p.memory.store(t+s*4,p.resolve("dsound.dll",method_name(k,s)),32);st.vtables[k]=t;}
    const U32 at=p.allocate_small(8);p.memory.store(at,st.vtables[k],32);p.memory.store(at+4,0,32);
    st.objects[at]=Object{k,std::move(b),1};return at;
}
Object& object(Process& p,U32 at){auto it=state().objects.find(at);if(it==state().objects.end())throw GuestFault(FaultKind::unsupported,p.cpu.eip,"DirectSound: unknown object "+hex(at));return it->second;}
float gain_db(long hundredths){return hundredths<=-10000?0.f:float(std::pow(10.0,double(hundredths)/2000.0));}
// Signals notifications whose offsets lie in [from,to) (byte offsets, wrapping).
void notify_range(Process& p,Buffer& b,U32 from,U32 to,bool wrapped){
    for(auto [offset,event]:b.notify){
        if(offset==0xffffffffu)continue;
        const bool hit=wrapped?(offset>=from || offset<to):(offset>=from && offset<to);
        if(hit)guest_signal_event(p,event);
    }
}
void stop_notify(Process& p,Buffer& b){for(auto [offset,event]:b.notify)if(offset==0xffffffffu)guest_signal_event(p,event);}
void mix_buffer(Process& p,State& st,Buffer& b,std::size_t n){
    if(!b.playing || b.primary || !b.storage || !b.frames())return;
    const U32 total=b.frames();const double step=double(b.rate)/RATE;
    const float g=gain_db(b.volume),gl=g*(b.pan>0?gain_db(-b.pan):1.f),gr=g*(b.pan<0?gain_db(b.pan):1.f);
    // Copy the source frames this pump touches (plus one for interpolation).
    const std::size_t first=std::size_t(b.pos),span=std::min<std::size_t>(std::size_t(std::ceil(n*step))+2,b.looping?std::size_t(total)*2+2:total-first+1);
    st.scratch.resize(span*b.align);
    for(std::size_t done=0;done<span;){
        const std::size_t f=(first+done)%total;if(!b.looping && first+done>=total){std::fill(st.scratch.begin()+done*b.align,st.scratch.end(),b.bits==8?0x80:0);break;}
        const std::size_t run=std::min<std::size_t>(span-done,total-f);
        p.memory.copy_out(b.storage->address+U32(f*b.align),std::span(st.scratch.data()+done*b.align,run*b.align));done+=run;
    }
    auto sample=[&](std::size_t frame,unsigned ch)->float{
        const std::uint8_t* at=st.scratch.data()+frame*b.align+(b.channels>1?ch:0)*(b.bits/8);
        return b.bits==8?(float(*at)-128.f)/128.f:float(std::int16_t(at[0]|(at[1]<<8)))/32768.f;
    };
    const U32 old_byte=U32(std::size_t(b.pos)*b.align);double local=b.pos-double(first);bool ended=false;std::size_t produced=0;
    for(;produced<n;++produced){
        const std::size_t i=std::size_t(local);if(i+1>=span){break;}
        if(!b.looping && first+i>=total){ended=true;break;}
        const float t=float(local-double(i));
        const float l=sample(i,0)*(1-t)+sample(i+1,0)*t,r=sample(i,1)*(1-t)+sample(i+1,1)*t;
        st.mix[produced*2]+=l*gl;st.mix[produced*2+1]+=r*gr;local+=step;
    }
    double next=double(first)+local;
    if(!b.looping && next>=total)ended=true;
    if(ended){notify_range(p,b,old_byte,b.storage->bytes,false);b.playing=false;b.pos=0;stop_notify(p,b);return;}
    const bool wrapped=next>=total;next=std::fmod(next,double(total));b.pos=next;
    notify_range(p,b,old_byte,U32(std::size_t(next)*b.align),wrapped);
}
void mix_stream(State& st,Stream& s,std::size_t n){
    const double step=double(s.rate)/RATE;
    for(std::size_t k=0;k<n;++k){
        const std::size_t i=std::size_t(s.pos);if((i+1)*2+1>=s.samples.size())break;
        const float t=float(s.pos-double(i));
        st.mix[k*2]+=s.samples[i*2]*(1-t)+s.samples[i*2+2]*t;st.mix[k*2+1]+=s.samples[i*2+1]*(1-t)+s.samples[i*2+3]*t;s.pos+=step;
    }
    const std::size_t used=std::min<std::size_t>(std::size_t(s.pos),s.samples.size()/2);
    s.samples.erase(s.samples.begin(),s.samples.begin()+used*2);s.pos-=double(used);
}
}
void audio_pump(Process& p){
    auto& st=state();const auto now=std::chrono::steady_clock::now();
    if(now-st.last_pump<std::chrono::milliseconds(4))return;st.last_pump=now;
    if(!st.sink_tried){st.sink_tried=true;st.sink=make_host_audio_sink(RATE);st.start=now;}
    const std::uint64_t played=st.sink?st.sink->played_frames():std::uint64_t(std::chrono::duration<double>(now-st.start).count()*RATE);
    if(st.written+MAX_PUMP<played+LATENCY)st.written=played;          // underrun or stall: resynchronise
    if(st.written>=played+LATENCY)return;
    const std::size_t n=std::size_t(played+LATENCY-st.written);
    st.mix.assign(n*2,0.f);
    std::vector<std::shared_ptr<Buffer>> buffers;for(auto& [at,o]:st.objects)if(o.kind==Kind::buffer && o.buffer && std::find(buffers.begin(),buffers.end(),o.buffer)==buffers.end())buffers.push_back(o.buffer);
    for(auto& b:buffers)mix_buffer(p,st,*b,n);
    for(auto& [id,s]:st.streams)mix_stream(st,s,n);
    st.out.resize(n*2);for(std::size_t i=0;i<n*2;++i)st.out[i]=std::int16_t(std::clamp(st.mix[i],-1.f,1.f)*32767.f);
    if(st.sink)st.sink->write(st.out.data(),n);
    // WINRECOMP_AUDIO_DUMP=<file>: raw 44.1 kHz stereo s16le copy of the mix, for checking output without listening.
    static std::FILE* dump=[]{const char* path=std::getenv("WINRECOMP_AUDIO_DUMP");return path?std::fopen(path,"wb"):nullptr;}();
    if(dump){std::fwrite(st.out.data(),2,n*2,dump);std::fflush(dump);}
    st.written+=n;
}
U32 audio_open_stream(Process&,unsigned rate){auto& st=state();const U32 id=st.next_stream++;st.streams[id].rate=rate;return id;}
void audio_push_stream(Process&,U32 id,const float* frames,std::size_t count){auto it=state().streams.find(id);if(it!=state().streams.end())it->second.samples.insert(it->second.samples.end(),frames,frames+count*2);}
std::size_t audio_stream_queued(Process&,U32 id){auto it=state().streams.find(id);return it==state().streams.end()?0:it->second.samples.size()/2;}
void audio_close_stream(Process&,U32 id){state().streams.erase(id);}

void install_audio(Process& p){
    auto mm=[&](const char* name,unsigned n,std::function<U32(Process&)> f){p.register_api("winmm.dll",name,n,std::move(f));};
    mm("waveOutGetNumDevs",0,[](Process&){return 1u;});
    mm("waveOutGetDevCapsA",3,[](Process& q){
        // WAVEOUTCAPSA: wMid wPid vDriverVersion szPname[32] dwFormats wChannels wReserved1 dwSupport
        if(arg(q,0)!=0 && arg(q,0)!=0xffffffffu)return 2u;if(arg(q,2)<52)return 11u;
        std::vector<std::uint8_t> caps(52,0);const char name[]="WinRecomp Audio";std::memcpy(caps.data()+8,name,sizeof name);
        const U32 formats=0xfff,support=0x0c;std::memcpy(caps.data()+40,&formats,4);caps[44]=2;std::memcpy(caps.data()+48,&support,4);
        q.memory.copy_in(arg(q,1),caps);return 0u;});
    // The mixer is used only for the master-volume slider; report none.
    mm("mixerGetNumDevs",0,[](Process&){return 0u;});
    mm("mixerOpen",5,[](Process& q){if(arg(q,0))q.memory.store(arg(q,0),0,32);return 2u;});
    mm("mixerGetDevCapsA",3,[](Process&){return 2u;});
    for(const char* n:{"mixerGetLineInfoA","mixerGetLineControlsA","mixerGetControlDetailsA","mixerSetControlDetails"})mm(n,3,[](Process&){return 5u;});
    mm("mixerClose",1,[](Process&){return 5u;});
    // MSACM: only metrics are queried (codec count, largest format); streams are never opened.
    p.register_api("msacm32.dll","acmMetrics",3,[](Process& q){const U32 m=arg(q,1);U32 v=0;if(m==1 || m==2)v=1;else if(m==50)v=50;else return 8u;if(arg(q,2))q.memory.store(arg(q,2),v,32);return 0u;});
    p.register_api("msacm32.dll","acmStreamClose",2,[](Process&){return 0u;});
    p.register_api("msacm32.dll","acmStreamUnprepareHeader",3,[](Process&){return 0u;});
    // DirectSoundCreate(guid, out, outer)
    p.register_api("dsound.dll","#1",3,[](Process& q){if(!arg(q,1))return DSERR_INVALIDPARAM;q.memory.store(arg(q,1),make_object(q,Kind::sound,nullptr),32);return DS_OK;});
    std::map<std::pair<Kind,unsigned>,std::pair<unsigned,std::function<U32(Process&)>>> methods;
    auto method=[&](Kind k,unsigned s,unsigned n,std::function<U32(Process&)> f){methods[{k,s}]={n,std::move(f)};};
    auto iid_is=[](Process& q,U32 at,U32 first){return q.memory.load(at,32)==first;};
    for(Kind k:{Kind::sound,Kind::buffer,Kind::notify}){
        method(k,1,1,[](Process& q){return ++object(q,arg(q,0)).refs;});
        method(k,2,1,[](Process& q){auto& o=object(q,arg(q,0));const U32 r=--o.refs;
            if(!r){auto buffer=o.buffer;const bool is_buffer=o.kind==Kind::buffer;state().objects.erase(arg(q,0));
                if(is_buffer && buffer && buffer->storage && buffer->storage.use_count()==1 && buffer->storage->address)guest_heap_free(q,buffer->storage->address);}
            return r;});
    }
    // QueryInterface: IUnknown/own interface returns itself; IDirectSoundNotify from a buffer.
    method(Kind::sound,0,3,[=](Process& q){auto& o=object(q,arg(q,0));(void)o;if(iid_is(q,arg(q,1),0) || iid_is(q,arg(q,1),0x279afa83u)){++o.refs;q.memory.store(arg(q,2),arg(q,0),32);return DS_OK;}q.memory.store(arg(q,2),0,32);return E_NOINTERFACE_;});
    method(Kind::buffer,0,3,[=](Process& q){auto& o=object(q,arg(q,0));
        if(iid_is(q,arg(q,1),0xb0210783u)){q.memory.store(arg(q,2),make_object(q,Kind::notify,o.buffer),32);return DS_OK;}
        if(iid_is(q,arg(q,1),0) || iid_is(q,arg(q,1),0x279afa85u)){++o.refs;q.memory.store(arg(q,2),arg(q,0),32);return DS_OK;}
        q.memory.store(arg(q,2),0,32);return E_NOINTERFACE_;});
    method(Kind::notify,0,3,[](Process& q){q.memory.store(arg(q,2),0,32);return E_NOINTERFACE_;});
    method(Kind::notify,3,3,[](Process& q){auto& b=*object(q,arg(q,0)).buffer;b.notify.clear();
        for(U32 i=0;i<arg(q,1);++i)b.notify.emplace_back(q.memory.load(arg(q,2)+i*8,32),q.memory.load(arg(q,2)+i*8+4,32));return DS_OK;});
    // IDirectSound
    method(Kind::sound,3,4,[](Process& q){   // CreateSoundBuffer(desc, out, outer)
        const U32 desc=arg(q,1);if(!desc || !arg(q,2))return DSERR_INVALIDPARAM;
        const U32 flags=q.memory.load(desc+4,32),bytes=q.memory.load(desc+8,32),wfx=q.memory.load(desc+16,32);
        auto b=std::make_shared<Buffer>();
        if(flags&DSBCAPS_PRIMARYBUFFER){b->primary=true;}
        else{
            if(!wfx || !bytes || bytes>64u*1024*1024)return DSERR_INVALIDPARAM;
            const unsigned tag=q.memory.load(wfx,16),ch=q.memory.load(wfx+2,16),rate=q.memory.load(wfx+4,32),bits=q.memory.load(wfx+14,16);
            if(tag!=1 || (ch!=1 && ch!=2) || (bits!=8 && bits!=16) || !rate)throw GuestFault(FaultKind::unsupported,q.cpu.eip,"DirectSound: unsupported buffer format tag="+std::to_string(tag)+" ch="+std::to_string(ch)+" bits="+std::to_string(bits));
            b->channels=ch;b->bits=bits;b->align=ch*bits/8;b->rate=b->base_rate=rate;
            b->storage=std::make_shared<Storage>(Storage{guest_heap_alloc(q,bytes),bytes});
            std::vector<std::uint8_t> silence(bytes,bits==8?0x80:0);q.memory.copy_in(b->storage->address,silence);
        }
        q.memory.store(arg(q,2),make_object(q,Kind::buffer,b),32);return DS_OK;});
    method(Kind::sound,4,2,[](Process& q){const U32 caps=arg(q,1);const U32 size=q.memory.load(caps,32);std::vector<std::uint8_t> z(std::min<U32>(size,96),0);q.memory.copy_in(caps,z);q.memory.store(caps,size,32);q.memory.store(caps+4,0x0f0f,32);return DS_OK;});
    method(Kind::sound,5,3,[](Process& q){   // DuplicateSoundBuffer(original, out)
        auto& src=*object(q,arg(q,1)).buffer;auto b=std::make_shared<Buffer>(src);b->playing=false;b->pos=0;b->notify.clear();b->refs=1;
        q.memory.store(arg(q,2),make_object(q,Kind::buffer,b),32);return DS_OK;});
    method(Kind::sound,6,3,[](Process&){return DS_OK;});
    method(Kind::sound,7,1,[](Process&){return DS_OK;});
    method(Kind::sound,8,2,[](Process& q){q.memory.store(arg(q,1),0x00000002u,32);return DS_OK;});
    method(Kind::sound,9,2,[](Process&){return DS_OK;});
    method(Kind::sound,10,2,[](Process&){return DS_OK;});
    // IDirectSoundBuffer
    auto buf=[](Process& q)->Buffer&{auto& o=object(q,arg(q,0));if(o.kind!=Kind::buffer || !o.buffer)throw GuestFault(FaultKind::unsupported,q.cpu.eip,"DirectSound: not a buffer");return *o.buffer;};
    method(Kind::buffer,3,2,[=](Process& q){auto& b=buf(q);const U32 caps=arg(q,1);q.memory.store(caps+4,b.primary?1u:0xe0u,32);q.memory.store(caps+8,b.storage?b.storage->bytes:0,32);q.memory.store(caps+12,0,32);q.memory.store(caps+16,0,32);return DS_OK;});
    method(Kind::buffer,4,3,[=](Process& q){audio_pump(q);auto& b=buf(q);
        const U32 play=U32(std::size_t(b.pos))*b.align,size=b.storage?b.storage->bytes:0;
        if(arg(q,1))q.memory.store(arg(q,1),play,32);
        if(arg(q,2))q.memory.store(arg(q,2),size?(play+b.align*(b.rate/100))%size:0,32);return DS_OK;});
    method(Kind::buffer,5,4,[=](Process& q){auto& b=buf(q);
        std::vector<std::uint8_t> w(18,0);w[0]=1;w[2]=std::uint8_t(b.channels);std::memcpy(w.data()+4,&b.base_rate,4);const U32 avg=b.base_rate*b.align;std::memcpy(w.data()+8,&avg,4);w[12]=std::uint8_t(b.align);w[14]=std::uint8_t(b.bits);
        if(arg(q,1))q.memory.copy_in(arg(q,1),std::span(w.data(),std::min<std::size_t>(arg(q,2),18)));if(arg(q,3))q.memory.store(arg(q,3),18,32);return DS_OK;});
    method(Kind::buffer,6,2,[=](Process& q){q.memory.store(arg(q,1),U32(buf(q).volume),32);return DS_OK;});
    method(Kind::buffer,7,2,[=](Process& q){q.memory.store(arg(q,1),U32(buf(q).pan),32);return DS_OK;});
    method(Kind::buffer,8,2,[=](Process& q){q.memory.store(arg(q,1),buf(q).rate,32);return DS_OK;});
    method(Kind::buffer,9,2,[=](Process& q){audio_pump(q);auto& b=buf(q);q.memory.store(arg(q,1),b.playing?(b.looping?5u:1u):0u,32);return DS_OK;});
    method(Kind::buffer,10,3,[](Process&){return DS_OK;});
    method(Kind::buffer,11,8,[=](Process& q){   // Lock(offset, bytes, p1, b1, p2, b2, flags)
        auto& b=buf(q);if(!b.storage)return DSERR_INVALIDPARAM;const U32 size=b.storage->bytes;
        U32 offset=arg(q,1),bytes=arg(q,2);const U32 flags=arg(q,7);
        if(flags&DSBLOCK_FROMWRITECURSOR)offset=(U32(std::size_t(b.pos))*b.align+b.align*(b.rate/100))%size;
        if(flags&DSBLOCK_ENTIREBUFFER)bytes=size;
        if(offset>=size || bytes>size)return DSERR_INVALIDPARAM;
        const U32 first=std::min(bytes,size-offset);
        q.memory.store(arg(q,3),b.storage->address+offset,32);q.memory.store(arg(q,4),first,32);
        if(arg(q,5))q.memory.store(arg(q,5),bytes>first?b.storage->address:0,32);
        if(arg(q,6))q.memory.store(arg(q,6),bytes-first,32);return DS_OK;});
    method(Kind::buffer,12,4,[=](Process& q){auto& b=buf(q);if(std::getenv("WINRECOMP_TRACE_AUDIO"))std::fprintf(stderr,"[ds] %08x Play flags=%u bytes=%u rate=%u ch=%u vol=%ld\n",arg(q,0),arg(q,3),b.storage?b.storage->bytes:0,b.rate,b.channels,b.volume);b.looping=(arg(q,3)&DSBPLAY_LOOPING)!=0;b.playing=true;audio_pump(q);return DS_OK;});
    method(Kind::buffer,13,2,[=](Process& q){auto& b=buf(q);if(b.storage && b.align)b.pos=double((arg(q,1)%std::max<U32>(b.storage->bytes,1))/b.align);return DS_OK;});
    method(Kind::buffer,14,2,[](Process&){return DS_OK;});   // primary SetFormat: the host mixer resamples
    method(Kind::buffer,15,2,[=](Process& q){buf(q).volume=long(std::int32_t(arg(q,1)));if(std::getenv("WINRECOMP_TRACE_AUDIO"))std::fprintf(stderr,"[ds] %08x SetVolume %ld\n",arg(q,0),buf(q).volume);return DS_OK;});
    method(Kind::buffer,16,2,[=](Process& q){buf(q).pan=long(std::int32_t(arg(q,1)));return DS_OK;});
    method(Kind::buffer,17,2,[=](Process& q){auto& b=buf(q);b.rate=arg(q,1)?arg(q,1):b.base_rate;return DS_OK;});
    method(Kind::buffer,18,1,[=](Process& q){auto& b=buf(q);if(b.playing){b.playing=false;stop_notify(q,b);}return DS_OK;});
    method(Kind::buffer,19,5,[](Process&){return DS_OK;});
    method(Kind::buffer,20,1,[](Process&){return DS_OK;});
    for(Kind k:{Kind::sound,Kind::buffer,Kind::notify})for(unsigned s=0;s<slot_count(k);++s){
        auto it=methods.find({k,s});
        if(it==methods.end())p.register_api("dsound.dll",method_name(k,s),1,[k,s](Process& q)->U32{throw GuestFault(FaultKind::unsupported,q.cpu.eip,std::string("DirectSound: unimplemented ")+kind_name(k)+" slot "+std::to_string(s));});
        else p.register_api("dsound.dll",method_name(k,s),it->second.first,it->second.second);
    }
    // Keep sound flowing while the guest only waits or polls the clock.
    p.wrap_api("winmm.dll","timeGetTime",[](Process& q,const std::function<U32(Process&)>& prev){const U32 v=prev(q);audio_pump(q);return v;});
    p.wrap_api("kernel32.dll","Sleep",[](Process& q,const std::function<U32(Process&)>& prev){const U32 v=prev(q);audio_pump(q);return v;});
}
}
