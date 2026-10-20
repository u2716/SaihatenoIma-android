// libpng 1.2 (cdecl, by ordinal from the title's own libpng.dll) as a host
// shim. png_struct/png_info are guest blocks: png_jmpbuf(png) is the first
// field of png_struct in libpng 1.2, so the guest's setjmp writes into ours and
// an error longjmps back through it. Image bytes are pulled through the
// guest's read callback chunk by chunk and decoded with lodepng into the
// PNG's own colour type; only png_set_strip_16 is applied as a transform.
#include "winrecomp/process.hpp"
#include "lodepng.h"
#include <map>
#include <vector>
#include <array>
#include <cstdio>
#include <functional>
namespace wr {
namespace {
struct Png {
    bool write{};U32 info{},io{},read_fn{},write_fn{},flush_fn{};
    unsigned width{},height{},depth{},color{},interlace{};bool strip16{},updated{};
    std::vector<std::uint8_t> pixels;unsigned next_row{};
    std::vector<std::uint8_t> palette;U32 palette_guest{};
    std::vector<std::uint8_t> written;
};
std::map<U32,Png> pngs;   // keyed by guest png_struct address
U32 arg(Process& p,unsigned n){return p.argument(n);}
unsigned channels(unsigned color){switch(color){case 0:return 1;case 2:return 3;case 3:return 1;case 4:return 2;case 6:return 4;default:return 0;}}
Png& png(Process& p,U32 at){auto it=pngs.find(at);if(it==pngs.end())throw GuestFault(FaultKind::unsupported,p.cpu.eip,"libpng shim: unknown png_struct "+hex(at));return it->second;}
U32 zeroed(Process& p,U32 size){const U32 a=guest_heap_alloc(p,size);if(!a)throw GuestFault(FaultKind::unsupported,p.cpu.eip,"libpng shim: guest heap exhausted");std::vector<std::uint8_t> z(size,0);p.memory.copy_in(a,z);return a;}
unsigned out_depth(const Png& s){return s.strip16 && s.depth==16?8u:s.depth;}
U32 row_bytes(const Png& s,unsigned depth){return U32((std::uint64_t(s.width)*channels(s.color)*depth+7)/8);}
// png_error: the guest set up png_jmpbuf(png) == first bytes of png_struct.
[[noreturn]] void fail(Process& p,U32 at,const std::string& why){
    std::fprintf(stderr,"[libpng shim] error: %s\n",why.c_str());
    guest_longjmp(p,at,1);
    throw GuestFault(FaultKind::unsupported,p.cpu.eip,"unreachable");
}
std::vector<std::uint8_t> pull(Process& p,Png& s,U32 at,U32 n){
    std::vector<std::uint8_t> out(n);if(!n)return out;
    const U32 buffer=zeroed(p,n);
    p.callback(s.read_fn,std::array<U32,3>{at,buffer,n},false);
    p.memory.copy_out(buffer,out);guest_heap_free(p,buffer);return out;
}
void read_whole_png(Process& p,U32 at) {
    auto& s=png(p,at);if(!s.read_fn)fail(p,at,"png_read_info without png_set_read_fn");
    std::vector<std::uint8_t> data=pull(p,s,at,8);
    static const std::uint8_t sig[8]={137,80,78,71,13,10,26,10};
    if(!std::equal(data.begin(),data.end(),sig))fail(p,at,"not a PNG signature");
    for(unsigned chunks=0;;++chunks) {
        if(chunks>100000)fail(p,at,"too many PNG chunks");
        auto head=pull(p,s,at,8);data.insert(data.end(),head.begin(),head.end());
        const U32 len=(U32(head[0])<<24)|(U32(head[1])<<16)|(U32(head[2])<<8)|head[3];
        if(len>0x7fffffffu || data.size()+len>256u*1024*1024)fail(p,at,"oversized PNG chunk");
        auto body=pull(p,s,at,len+4);data.insert(data.end(),body.begin(),body.end());
        if(head[4]=='I' && head[5]=='E' && head[6]=='N' && head[7]=='D')break;
    }
    lodepng::State state;state.decoder.color_convert=0;   // keep the PNG's own format
    unsigned w=0,h=0;std::vector<unsigned char> raw;
    if(const auto e=lodepng::decode(raw,w,h,state,data))fail(p,at,std::string("decode: ")+lodepng_error_text(e));
    auto& c=state.info_png.color;
    s.width=w;s.height=h;s.depth=c.bitdepth;s.color=unsigned(c.colortype);s.interlace=state.info_png.interlace_method;
    if(s.color==3)for(std::size_t n=0;n<c.palettesize;++n)for(int k=0;k<3;++k)s.palette.push_back(c.palette[n*4+k]);
    s.pixels.assign(raw.begin(),raw.end());s.next_row=0;
}
}
void install_libpng(Process& p){
    auto f=[&](unsigned ordinal,unsigned n,std::function<U32(Process&)> fn){p.register_api("libpng.dll","#"+std::to_string(ordinal),n,std::move(fn),true);};
    f(8,4,[](auto& q){const U32 at=zeroed(q,1024);pngs[at]=Png{};return at;});                            // png_create_read_struct
    f(9,4,[](auto& q){const U32 at=zeroed(q,1024);Png s;s.write=true;pngs[at]=s;return at;});               // png_create_write_struct
    f(7,1,[](auto& q){auto& s=png(q,arg(q,0));s.info=zeroed(q,512);return s.info;});                       // png_create_info_struct
    f(122,3,[](auto& q){auto& s=png(q,arg(q,0));s.io=arg(q,1);s.read_fn=arg(q,2);return 0u;});             // png_set_read_fn
    f(147,4,[](auto& q){auto& s=png(q,arg(q,0));s.io=arg(q,1);s.write_fn=arg(q,2);s.flush_fn=arg(q,3);return 0u;}); // png_set_write_fn
    f(39,1,[](auto& q){return png(q,arg(q,0)).io;});                                                       // png_get_io_ptr
    f(76,2,[](auto& q){read_whole_png(q,arg(q,0));return 0u;});                                            // png_read_info
    f(136,1,[](auto& q){png(q,arg(q,0)).strip16=true;return 0u;});                                         // png_set_strip_16
    f(81,2,[](auto& q){png(q,arg(q,0)).updated=true;return 0u;});                                          // png_read_update_info
    f(17,9,[](auto& q){                                                                                     // png_get_IHDR
        auto& s=png(q,arg(q,0));const std::array<U32,7> v{s.width,s.height,s.updated?out_depth(s):s.depth,s.color,s.interlace,0,0};
        for(unsigned n=0;n<7;++n)if(arg(q,2+n))q.memory.store(arg(q,2+n),v[n],32);return 1u;});
    f(48,2,[](auto& q){auto& s=png(q,arg(q,0));return row_bytes(s,s.updated?out_depth(s):s.depth);});      // png_get_rowbytes
    f(18,4,[](auto& q){                                                                                     // png_get_PLTE
        auto& s=png(q,arg(q,0));if(s.palette.empty())return 0u;
        if(!s.palette_guest){s.palette_guest=zeroed(q,U32(s.palette.size()));q.memory.copy_in(s.palette_guest,s.palette);}
        q.memory.store(arg(q,2),s.palette_guest,32);q.memory.store(arg(q,3),U32(s.palette.size()/3),32);return 8u;});
    f(79,3,[](auto& q){                                                                                     // png_read_row
        const U32 at=arg(q,0);auto& s=png(q,at);if(s.next_row>=s.height)fail(q,at,"read past the last row");
        const U32 in=row_bytes(s,s.depth);std::vector<std::uint8_t> row(s.pixels.begin()+std::ptrdiff_t(std::size_t(s.next_row)*in),s.pixels.begin()+std::ptrdiff_t(std::size_t(s.next_row+1)*in));
        if(s.strip16 && s.depth==16){std::vector<std::uint8_t> narrow(row.size()/2);for(std::size_t k=0;k<narrow.size();++k)narrow[k]=row[k*2];row.swap(narrow);}
        for(U32 dest:{arg(q,1),arg(q,2)})if(dest)q.memory.copy_in(dest,row);
        ++s.next_row;return 0u;});
    f(74,2,[](auto&){return 0u;});                                                                          // png_read_end
    f(68,2,[](auto& q){return guest_heap_alloc(q,arg(q,1));});                                             // png_malloc
    f(15,2,[](auto& q){guest_heap_free(q,arg(q,1));return 0u;});                                           // png_free
    auto destroy=[](Process& q,U32 png_pp,U32 info_pp){
        const U32 at=png_pp?q.memory.load(png_pp,32):0u;
        if(at){auto it=pngs.find(at);if(it!=pngs.end()){if(it->second.info)guest_heap_free(q,it->second.info);if(it->second.palette_guest)guest_heap_free(q,it->second.palette_guest);pngs.erase(it);}guest_heap_free(q,at);q.memory.store(png_pp,0,32);}
        if(info_pp)q.memory.store(info_pp,0,32);
    };
    f(12,3,[destroy](auto& q){destroy(q,arg(q,0),arg(q,1));if(arg(q,2))q.memory.store(arg(q,2),0,32);return 0u;}); // png_destroy_read_struct
    f(13,2,[destroy](auto& q){destroy(q,arg(q,0),arg(q,1));return 0u;});                                  // png_destroy_write_struct
    f(83,9,[](auto& q){auto& s=png(q,arg(q,0));s.width=arg(q,2);s.height=arg(q,3);s.depth=arg(q,4);s.color=arg(q,5);s.interlace=arg(q,6);return 0u;}); // png_set_IHDR
    f(160,2,[](auto&){return 0u;});                                                                         // png_write_info
    f(164,2,[](auto& q){auto& s=png(q,arg(q,0));const U32 n=row_bytes(s,s.depth);std::vector<std::uint8_t> row(n);q.memory.copy_out(arg(q,1),row);s.written.insert(s.written.end(),row.begin(),row.end());return 0u;}); // png_write_row
    f(157,2,[](auto& q){                                                                                    // png_write_end
        const U32 at=arg(q,0);auto& s=png(q,at);std::vector<unsigned char> out;
        lodepng::State state;state.info_raw.colortype=LodePNGColorType(s.color);state.info_raw.bitdepth=s.depth;
        state.info_png.color.colortype=LodePNGColorType(s.color);state.info_png.color.bitdepth=s.depth;state.encoder.auto_convert=0;
        if(const auto e=lodepng::encode(out,s.written,s.width,s.height,state))fail(q,at,std::string("encode: ")+lodepng_error_text(e));
        const U32 buffer=zeroed(q,U32(out.size()));q.memory.copy_in(buffer,out);
        q.callback(s.write_fn,std::array<U32,3>{at,buffer,U32(out.size())},false);guest_heap_free(q,buffer);
        if(s.flush_fn)q.callback(s.flush_fn,std::array<U32,1>{at},false);return 0u;});
}
}
