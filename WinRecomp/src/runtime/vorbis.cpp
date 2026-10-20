// libvorbisfile.dll replacement (cdecl exports). ov_open_callbacks drains the
// guest's read callback into a host buffer and decodes it with stb_vorbis; the
// guest's OggVorbis_File storage is only used as the lookup key.
#include "winrecomp/process.hpp"
#include <array>
#include <map>
#include <memory>
#include <vector>
#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PUSHDATA_API
#include "stb_vorbis.c"
#undef L
#undef C
#undef R
namespace wr {
namespace {
struct File {
    std::vector<std::uint8_t> data;stb_vorbis* v{};stb_vorbis_info info{};U32 info_guest{};
    U32 datasource{},close{};std::vector<std::int16_t> pending;std::size_t pending_at{};
    ~File(){if(v)stb_vorbis_close(v);}
};
std::map<U32,std::unique_ptr<File>>& files(){static std::map<U32,std::unique_ptr<File>> f;return f;}
U32 arg(Process& p,unsigned n){return p.argument(n);}
File* find(Process& p,U32 vf){auto it=files().find(vf);if(it==files().end()){(void)p;return nullptr;}return it->second.get();}
constexpr U32 OV_EREAD=U32(-128),OV_EFAULT=U32(-129),OV_ENOTVORBIS=U32(-132),OV_EINVAL=U32(-131);
}
void install_vorbisfile(Process& p){
    auto ov=[&](const char* name,unsigned n,std::function<U32(Process&)> f){p.register_api("libvorbisfile.dll",name,n,std::move(f),true);};
    // ov_open_callbacks(datasource, vf, initial, ibytes, {read, seek, close, tell})
    ov("ov_open_callbacks",8,[](Process& q){
        const U32 ds=arg(q,0),vf=arg(q,1),initial=arg(q,2),ibytes=arg(q,3),read=arg(q,4),close=arg(q,6);
        if(!vf || !read)return OV_EINVAL;
        auto f=std::make_unique<File>();f->datasource=ds;f->close=close;
        if(initial && ibytes){f->data.resize(ibytes);q.memory.copy_out(initial,f->data);}
        constexpr U32 CHUNK=0x10000;const U32 scratch=guest_heap_alloc(q,CHUNK);
        for(;;){
            const std::array<U32,4> a{scratch,1,CHUNK,ds};const U32 got=q.callback(read,a,false);
            if(got==0)break;if(got>CHUNK){guest_heap_free(q,scratch);return OV_EREAD;}
            const auto at=f->data.size();f->data.resize(at+got);q.memory.copy_out(scratch,std::span(f->data.data()+at,got));
            if(f->data.size()>256u*1024*1024){guest_heap_free(q,scratch);return OV_EFAULT;}
        }
        guest_heap_free(q,scratch);
        int error=0;f->v=stb_vorbis_open_memory(f->data.data(),int(f->data.size()),&error,nullptr);
        if(!f->v)return OV_ENOTVORBIS;
        f->info=stb_vorbis_get_info(f->v);
        // vorbis_info: version channels rate bitrate_upper bitrate_nominal bitrate_lower bitrate_window codec_setup
        f->info_guest=guest_heap_alloc(q,32);
        const std::array<U32,8> vi{0,U32(f->info.channels),f->info.sample_rate,0,0,0,0,0};
        for(unsigned i=0;i<8;++i)q.memory.store(f->info_guest+i*4,vi[i],32);
        q.memory.store(vf,ds,32);   // OggVorbis_File::datasource
        files()[vf]=std::move(f);return 0u;});
    ov("ov_clear",1,[](Process& q){
        auto it=files().find(arg(q,0));if(it==files().end())return 0u;
        auto f=std::move(it->second);files().erase(it);
        if(f->info_guest)guest_heap_free(q,f->info_guest);
        if(f->close){const std::array<U32,1> a{f->datasource};q.callback(f->close,a,false);}
        return 0u;});
    ov("ov_info",2,[](Process& q){auto* f=find(q,arg(q,0));return f?f->info_guest:0u;});
    ov("ov_pcm_total",2,[](Process& q){auto* f=find(q,arg(q,0));if(!f){q.cpu.r[EDX]=0xffffffffu;return OV_EINVAL;}
        const std::uint64_t n=stb_vorbis_stream_length_in_samples(f->v);q.cpu.r[EDX]=U32(n>>32);return U32(n);});
    ov("ov_pcm_seek",3,[](Process& q){auto* f=find(q,arg(q,0));if(!f)return OV_EINVAL;
        const std::uint64_t pos=std::uint64_t(arg(q,1))|(std::uint64_t(arg(q,2))<<32);
        f->pending.clear();f->pending_at=0;return stb_vorbis_seek(f->v,unsigned(pos))?0u:OV_EINVAL;});
    // ov_read(vf, buffer, length, bigendianp, word, sgned, bitstream*): 16-bit signed little-endian only.
    ov("ov_read",7,[](Process& q){auto* f=find(q,arg(q,0));if(!f)return OV_EINVAL;
        if(arg(q,3) || arg(q,4)!=2 || !arg(q,5))throw GuestFault(FaultKind::unsupported,q.cpu.eip,"ov_read: only 16-bit signed little-endian output is supported");
        if(arg(q,6))q.memory.store(arg(q,6),0,32);
        const int ch=f->info.channels;
        if(f->pending_at>=f->pending.size()){
            f->pending.resize(std::size_t(4096)*ch);f->pending_at=0;
            const int frames=stb_vorbis_get_samples_short_interleaved(f->v,ch,f->pending.data(),int(f->pending.size()));
            f->pending.resize(std::size_t(frames>0?frames:0)*ch);if(f->pending.empty())return 0u;
        }
        const std::size_t want=(arg(q,2)/(2*ch))*ch,left=f->pending.size()-f->pending_at,n=std::min(want,left);
        if(!n)return 0u;
        q.memory.copy_in(arg(q,1),std::span(reinterpret_cast<const std::uint8_t*>(f->pending.data()+f->pending_at),n*2));
        f->pending_at+=n;return U32(n*2);});
}
}
