// Software DirectDraw (IDirectDraw/IDirectDraw2, IDirectDrawSurface 1-3,
// IDirectDrawClipper). Surface pixels live in guest memory, so Lock() returns
// a guest pointer the program's own blitters write through. Only the final
// Blt onto the primary surface touches the host: it is presented into the
// clipper/cooperative window. Unimplemented methods stop with interface:slot.
#include "winrecomp/directdraw.hpp"
#include "winrecomp/process.hpp"
#include "winrecomp/platform.hpp"
#include "lodepng.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <bit>
#include <functional>
#include <array>
#include <cstring>
#include <map>
#include <sstream>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
namespace wr {
// Host-side copy of what the window shows (client coordinates), kept for
// snapshots and for hosts that present from memory. WINRECOMP_SNAPSHOT=<dir>:
// when <dir>/snap.req exists, its first line names the PNG written next to it.
namespace frame_canvas {
std::vector<std::uint32_t> pixels;unsigned width{},height{};
void snapshot_if_requested(const std::vector<std::uint32_t>& pixels=frame_canvas::pixels,unsigned width=frame_canvas::width,unsigned height=frame_canvas::height){
    static const char* dir=std::getenv("WINRECOMP_SNAPSHOT");if(!dir || pixels.empty())return;
    const std::filesystem::path req=std::filesystem::path(dir)/"snap.req";std::error_code ec;if(!std::filesystem::exists(req,ec))return;
    std::string name;{std::ifstream in(req);std::getline(in,name);}std::filesystem::remove(req,ec);
    while(!name.empty() && (name.back()==char(13) || name.back()==char(32)))name.pop_back();if(name.empty())name="snap";
    std::vector<unsigned char> rgba(pixels.size()*4);
    for(std::size_t i=0;i<pixels.size();++i){const auto v=pixels[i];rgba[i*4]=std::uint8_t(v>>16);rgba[i*4+1]=std::uint8_t(v>>8);rgba[i*4+2]=std::uint8_t(v);rgba[i*4+3]=255;}
    lodepng::encode((std::filesystem::path(dir)/(name+".png")).string(),rgba,width,height);
}
// Draws src (sw x sh) scaled into the client rectangle (x,y,w,h).
void draw(int x,int y,int w,int h,const std::uint32_t* src,unsigned sw,unsigned sh){
    if(w<=0 || h<=0 || !sw || !sh)return;
    const unsigned need_w=unsigned(std::max(0,x+w)),need_h=unsigned(std::max(0,y+h));
    if(need_w>width || need_h>height){std::vector<std::uint32_t> grown(std::size_t(std::max(width,need_w))*std::max(height,need_h),0);for(unsigned r=0;r<height;++r)std::copy_n(pixels.data()+std::size_t(r)*width,width,grown.data()+std::size_t(r)*std::max(width,need_w));pixels.swap(grown);width=std::max(width,need_w);height=std::max(height,need_h);}
    for(int r=std::max(0,y);r<y+h;++r){const unsigned sy=unsigned(std::uint64_t(r-y)*sh/unsigned(h));for(int c=std::max(0,x);c<x+w;++c){const unsigned sx=unsigned(std::uint64_t(c-x)*sw/unsigned(w));pixels[std::size_t(r)*width+unsigned(c)]=src[std::size_t(sy)*sw+sx];}}
    snapshot_if_requested();
}
}
namespace {
enum class Kind:unsigned {draw=0,draw2=1,surface=2,clipper=3};
constexpr unsigned slot_count(Kind k){return k==Kind::draw?23u:k==Kind::draw2?24u:k==Kind::surface?40u:9u;}
const char* kind_name(Kind k){switch(k){case Kind::draw:return "IDirectDraw";case Kind::draw2:return "IDirectDraw2";case Kind::surface:return "IDirectDrawSurface";default:return "IDirectDrawClipper";}}
// Known IIDs (first dword is enough to distinguish the DirectDraw family).
constexpr U32 IID_DD1=0x6C14DB80u,IID_DD2=0xB3A6F3E0u,IID_DDS1=0x6C14DB81u,IID_DDS2=0x57805885u,IID_DDS3=0xDA044E00u;
constexpr U32 DDSD_CAPS=1,DDSD_HEIGHT=2,DDSD_WIDTH=4,DDSD_PITCH=8,DDSD_BACKBUFFERCOUNT=0x20,DDSD_LPSURFACE=0x800,DDSD_PIXELFORMAT=0x1000,DDSD_CKSRCBLT=0x10000;
constexpr U32 DDSCAPS_BACKBUFFER=4,DDSCAPS_COMPLEX=8,DDSCAPS_FLIP=0x10,DDSCAPS_OFFSCREENPLAIN=0x40,DDSCAPS_PRIMARYSURFACE=0x200,DDSCAPS_SYSTEMMEMORY=0x800,DDSCAPS_VIDEOMEMORY=0x4000;
constexpr U32 DDBLT_COLORFILL=0x400,DDBLT_KEYSRC=0x8000,DDBLT_KEYSRCOVERRIDE=0x10000,DDBLT_WAIT=0x1000000,DDBLT_DDFX=0x800,DDBLT_ROP=0x20000;
constexpr U32 DDBLTFAST_SRCCOLORKEY=1,DDBLTFAST_WAIT=0x10;
constexpr U32 DDCKEY_SRCBLT=8;
constexpr U32 HR_DD_OK=0,HR_DDERR_INVALIDPARAMS=0x80070057u,HR_DDERR_NOTFOUND=0x887600ffu,HR_DDERR_UNSUPPORTED=0x80004001u,HR_E_NOINTERFACE=0x80004002u,HR_DDERR_NOCLIPLIST=0x887600cdu;

struct Surface {
    U32 width{},height{},pitch{},bpp{32},pixels{},caps{},attached{};
    bool primary{},has_key{};U32 key_low{},key_high{};
    U32 clipper{};
    // GetDC state: a host memory DC over a DIB holding a copy of the pixels.
    std::uintptr_t dc_native{},dc_bitmap{},dc_old{};void* dc_bits{};U32 dc_token{};
};
struct Object {Kind kind;U32 refs{1};Surface surface;U32 hwnd{};U32 draw_hwnd{};};

class SoftDraw final:public DirectDrawBackend {
    Process& p;
    std::map<U32,Object> objects;
    std::map<Kind,U32> vtables;
    U32 cooperative_hwnd{};
    std::uint64_t created{},blits{},presents{},locks{};
public:
    explicit SoftDraw(Process& q):p(q){install();}
    void shutdown() noexcept override{}
    std::string report() const override{std::ostringstream o;o<<"{\"backend\":\"software\",\"objects_created\":"<<created<<",\"blits\":"<<blits<<",\"presents\":"<<presents<<",\"surface_locks\":"<<locks<<"}";return o.str();}
private:
    [[noreturn]] void stop(const std::string& why){throw GuestFault(FaultKind::unsupported,p.cpu.eip,"soft DirectDraw: "+why);}
    U32 arg(unsigned n){return p.argument(n);}
    Object& obj(U32 at,Kind k){auto it=objects.find(at);if(it==objects.end())stop("unknown COM object "+hex(at));
        // IDirectDraw and IDirectDraw2 share one implementation object.
        if(it->second.kind!=k && !((k==Kind::draw || k==Kind::draw2) && (it->second.kind==Kind::draw || it->second.kind==Kind::draw2)))stop("COM object "+hex(at)+" used through the wrong interface");
        return it->second;}
    U32 make(Kind k){
        const U32 at=p.allocate_small(8);p.memory.store(at,vtable(k),32);p.memory.store(at+4,U32(k),32);
        objects.emplace(at,Object{k});++created;return at;
    }
    U32 vtable(Kind k){
        if(auto it=vtables.find(k);it!=vtables.end())return it->second;
        const auto n=slot_count(k);const U32 table=p.allocate_small(n*4);
        for(unsigned slot=0;slot<n;++slot)p.memory.store(table+slot*4,p.resolve("ddraw.dll",method_name(k,slot)),32);
        vtables[k]=table;return table;
    }
    static std::string method_name(Kind k,unsigned slot){return std::string("SoftDD.")+kind_name(k)+"."+std::to_string(slot);}
    // Methods are collected first and each vtable slot is registered once.
    std::map<std::pair<Kind,unsigned>,std::pair<unsigned,std::function<U32()>>> pending;
    void method(Kind k,unsigned slot,unsigned args,std::function<U32()> f){pending[{k,slot}]={args,std::move(f)};}
    void register_methods(){
        for(Kind k:{Kind::draw,Kind::draw2,Kind::surface,Kind::clipper})for(unsigned slot=0;slot<slot_count(k);++slot){
            auto it=pending.find({k,slot});
            if(it==pending.end()){p.register_api("ddraw.dll",method_name(k,slot),1,[this,k,slot](Process&)->U32{stop(std::string("unimplemented ")+kind_name(k)+" method slot "+std::to_string(slot));});continue;}
            p.register_api("ddraw.dll",method_name(k,slot),it->second.first,[f=it->second.second](Process&){return f();});
        }
        pending.clear();
    }
    // ---- surface pixel helpers -------------------------------------------
    struct Rect{std::int32_t l,t,r,b;};
    Rect read_rect(U32 at,const Surface& s){
        if(!at)return {0,0,std::int32_t(s.width),std::int32_t(s.height)};
        return {std::bit_cast<std::int32_t>(p.memory.load(at,32)),std::bit_cast<std::int32_t>(p.memory.load(at+4,32)),std::bit_cast<std::int32_t>(p.memory.load(at+8,32)),std::bit_cast<std::int32_t>(p.memory.load(at+12,32))};
    }
    std::vector<U32> read_pixels(const Surface& s,Rect r){
        const U32 w=U32(r.r-r.l),h=U32(r.b-r.t);std::vector<U32> v(std::size_t(w)*h);std::vector<std::uint8_t> row(w*4);
        for(U32 y=0;y<h;++y){p.memory.copy_out(s.pixels+U32(r.t+std::int32_t(y))*s.pitch+U32(r.l)*4,row);std::memcpy(v.data()+std::size_t(y)*w,row.data(),row.size());}
        return v;
    }
    bool clip(Rect& r,const Surface& s){r.l=std::max(r.l,0);r.t=std::max(r.t,0);r.r=std::min<std::int32_t>(r.r,std::int32_t(s.width));r.b=std::min<std::int32_t>(r.b,std::int32_t(s.height));return r.r>r.l && r.b>r.t;}
    void write_pixels(Surface& d,Rect dr,const std::vector<U32>& src,U32 sw,U32 sh,bool keyed,U32 klo,U32 khi){
        const U32 dw=U32(dr.r-dr.l),dh=U32(dr.b-dr.t);std::vector<std::uint8_t> row(dw*4);
        for(U32 y=0;y<dh;++y){
            const U32 at=d.pixels+U32(dr.t+std::int32_t(y))*d.pitch+U32(dr.l)*4;
            if(keyed)p.memory.copy_out(at,row);
            const U32 sy=sh==dh?y:U32(std::uint64_t(y)*sh/dh);
            for(U32 x=0;x<dw;++x){const U32 sx=sw==dw?x:U32(std::uint64_t(x)*sw/dw);const U32 px=src[std::size_t(sy)*sw+sx];
                if(keyed && (px&0xffffffu)>=klo && (px&0xffffffu)<=khi)continue;std::memcpy(row.data()+x*4,&px,4);}
            p.memory.copy_in(at,row);
        }
    }
    void present(Surface& src_surface,Rect sr,U32 dst_x,U32 dst_y,U32 dst_w,U32 dst_h,bool screen_coordinates,U32 hwnd_token) {
        if(p.options.portable_gui){   // portable GUI: compose the client canvas and hand it to the platform host
            const auto pixels=read_pixels(src_surface,sr);const U32 sw=U32(sr.r-sr.l),sh=U32(sr.b-sr.t);(void)screen_coordinates;(void)hwnd_token;
            frame_canvas::draw(int(std::int32_t(dst_x)),int(std::int32_t(dst_y)),int(dst_w),int(dst_h),reinterpret_cast<const std::uint32_t*>(pixels.data()),sw,sh);
            if(auto* host=platform_host())host->present(frame_canvas::pixels.data(),frame_canvas::width,frame_canvas::height);++presents;return;
        }
#ifdef _WIN32
        if(!hwnd_token)hwnd_token=cooperative_hwnd;if(!hwnd_token)stop("primary-surface Blt without a clipper window or cooperative window");
        auto* gui=p.gui();HWND window=reinterpret_cast<HWND>(gui->native_window(hwnd_token));
        POINT origin{0,0};if(screen_coordinates)ClientToScreen(window,&origin);
        const auto pixels=read_pixels(src_surface,sr);const U32 sw=U32(sr.r-sr.l),sh=U32(sr.b-sr.t);
        BITMAPINFO info{};info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);info.bmiHeader.biWidth=LONG(sw);info.bmiHeader.biHeight=-LONG(sh);info.bmiHeader.biPlanes=1;info.bmiHeader.biBitCount=32;info.bmiHeader.biCompression=BI_RGB;
        HDC dc=GetDC(window);SetStretchBltMode(dc,COLORONCOLOR);
        StretchDIBits(dc,int(std::int32_t(dst_x))-origin.x,int(std::int32_t(dst_y))-origin.y,int(dst_w),int(dst_h),0,0,int(sw),int(sh),pixels.data(),&info,DIB_RGB_COLORS,SRCCOPY);
        frame_canvas::draw(int(std::int32_t(dst_x))-origin.x,int(std::int32_t(dst_y))-origin.y,int(dst_w),int(dst_h),reinterpret_cast<const std::uint32_t*>(pixels.data()),sw,sh);
        ReleaseDC(window,dc);++presents;
#else
        (void)src_surface;(void)sr;(void)dst_x;(void)dst_y;(void)dst_w;(void)dst_h;(void)screen_coordinates;(void)hwnd_token;stop("presentation backend not available on this host");
#endif
    }
    U32 primary_window(const Surface& s){if(s.clipper){auto it=objects.find(s.clipper);if(it!=objects.end() && it->second.hwnd)return it->second.hwnd;}return cooperative_hwnd;}
    U32 blt(U32 dst,U32 dst_rect,U32 src,U32 src_rect,U32 flags,U32 fx) {
        auto& d=obj(dst,Kind::surface).surface;
        if(flags&~(DDBLT_COLORFILL|DDBLT_KEYSRC|DDBLT_KEYSRCOVERRIDE|DDBLT_WAIT|0x2000000u/*DONOTWAIT*/))stop("unsupported Blt flags "+hex(flags));
        if(flags&DDBLT_COLORFILL){
            if(d.primary)stop("colour fill of the primary surface");
            auto r=read_rect(dst_rect,d);if(!clip(r,d))return HR_DD_OK;const U32 color=p.memory.load(fx+80,32);
            std::vector<std::uint8_t> row(U32(r.r-r.l)*4);for(std::size_t x=0;x<row.size();x+=4)std::memcpy(row.data()+x,&color,4);
            for(std::int32_t y=r.t;y<r.b;++y)p.memory.copy_in(d.pixels+U32(y)*d.pitch+U32(r.l)*4,row);++blits;return HR_DD_OK;
        }
        if(!src)stop("Blt without a source surface");
        auto& s=obj(src,Kind::surface).surface;auto sr=read_rect(src_rect,s);if(!clip(sr,s))return HR_DD_OK;
        bool keyed=false;U32 klo=0,khi=0;
        if(flags&DDBLT_KEYSRC){if(!s.has_key)return HR_DDERR_INVALIDPARAMS;keyed=true;klo=s.key_low;khi=s.key_high;}
        if(flags&DDBLT_KEYSRCOVERRIDE){keyed=true;klo=p.memory.load(fx+92,32);khi=p.memory.load(fx+96,32);}
        if(d.primary){
            if(keyed)stop("colour-keyed Blt to the primary surface");
            U32 x=0,y=0,w=U32(sr.r-sr.l),h=U32(sr.b-sr.t);bool screen=false;
            if(dst_rect){const auto r=read_rect(dst_rect,d);x=U32(r.l);y=U32(r.t);w=U32(r.r-r.l);h=U32(r.b-r.t);screen=true;}
            present(s,sr,x,y,w,h,screen,primary_window(d));++blits;return HR_DD_OK;
        }
        auto dr=dst_rect?read_rect(dst_rect,d):Rect{0,0,std::int32_t(d.width),std::int32_t(d.height)};
        if(dr.l<0 || dr.t<0 || dr.r>std::int32_t(d.width) || dr.b>std::int32_t(d.height))stop("Blt destination outside the surface (clipping not modelled)");
        if(dr.r<=dr.l || dr.b<=dr.t)return HR_DD_OK;
        const auto pixels=read_pixels(s,sr);write_pixels(d,dr,pixels,U32(sr.r-sr.l),U32(sr.b-sr.t),keyed,klo,khi);++blits;return HR_DD_OK;
    }
    U32 bltfast(U32 dst,U32 x,U32 y,U32 src,U32 src_rect,U32 trans){
        auto& d=obj(dst,Kind::surface).surface;auto& s=obj(src,Kind::surface).surface;
        if(trans&~(DDBLTFAST_SRCCOLORKEY|DDBLTFAST_WAIT))stop("unsupported BltFast flags "+hex(trans));
        if(d.primary)stop("BltFast to the primary surface");
        auto sr=read_rect(src_rect,s);if(!clip(sr,s))return HR_DD_OK;
        Rect dr{std::bit_cast<std::int32_t>(x),std::bit_cast<std::int32_t>(y),0,0};dr.r=dr.l+(sr.r-sr.l);dr.b=dr.t+(sr.b-sr.t);
        if(dr.l<0 || dr.t<0 || dr.r>std::int32_t(d.width) || dr.b>std::int32_t(d.height))return 0x887600e9u; // DDERR_INVALIDRECT
        const bool keyed=(trans&DDBLTFAST_SRCCOLORKEY)!=0;if(keyed && !s.has_key)return HR_DDERR_INVALIDPARAMS;
        write_pixels(d,dr,read_pixels(s,sr),U32(sr.r-sr.l),U32(sr.b-sr.t),keyed,s.key_low,s.key_high);++blits;return HR_DD_OK;
    }
    void write_pixel_format(U32 at,const Surface& s){
        const std::array<U32,8> v{32,0x40,0,s.bpp,0xff0000,0xff00,0xff,0};for(unsigned n=0;n<8;++n)p.memory.store(at+n*4,v[n],32);
    }
    void write_desc(U32 at,const Surface& s,U32 lp_surface){
        const U32 size=p.memory.load(at,32);if(size!=108 && size!=124)stop("surface description size "+std::to_string(size));
        for(U32 o=4;o<size;o+=4)p.memory.store(at+o,0,32);
        p.memory.store(at+4,DDSD_CAPS|DDSD_HEIGHT|DDSD_WIDTH|DDSD_PITCH|DDSD_PIXELFORMAT|(lp_surface?DDSD_LPSURFACE:0u),32);
        p.memory.store(at+8,s.height,32);p.memory.store(at+12,s.width,32);p.memory.store(at+16,s.pitch,32);p.memory.store(at+36,lp_surface,32);
        write_pixel_format(at+72,s);p.memory.store(at+104,s.caps,32);
    }
    U32 create_surface(U32 desc,U32 out){
        const U32 size=p.memory.load(desc,32);if(size!=108)stop("CreateSurface expects a 108-byte DDSURFACEDESC");
        const U32 flags=p.memory.load(desc+4,32),caps=(flags&DDSD_CAPS)?p.memory.load(desc+104,32):0u;
        Surface s;s.caps=caps;
        if(caps&DDSCAPS_PRIMARYSURFACE){
            if(flags&DDSD_BACKBUFFERCOUNT)stop("flipping primary chains (exclusive mode) are not modelled");
#ifdef _WIN32
            s.width=U32(GetSystemMetrics(SM_CXSCREEN));s.height=U32(GetSystemMetrics(SM_CYSCREEN));
#else
            s.width=1280;s.height=720;
#endif
            s.primary=true;s.pitch=s.width*4;
        } else {
            if(!(flags&DDSD_WIDTH) || !(flags&DDSD_HEIGHT))stop("offscreen surface without explicit size");
            s.width=p.memory.load(desc+12,32);s.height=p.memory.load(desc+8,32);
            if(!s.width || !s.height || std::uint64_t(s.width)*s.height>16u*1024*1024)stop("surface size out of range");
            if(flags&DDSD_PIXELFORMAT){const U32 pf=desc+72;const U32 bits=p.memory.load(pf+12,32),pfflags=p.memory.load(pf+4,32);
                if(!(pfflags&0x40) || bits!=32 || p.memory.load(pf+16,32)!=0xff0000u)stop("only X8R8G8B8 offscreen surfaces are modelled (requested "+std::to_string(bits)+" bpp)");}
            s.pitch=s.width*4;s.pixels=p.allocate_bytes(std::size_t(s.pitch)*s.height);
            if(flags&DDSD_CKSRCBLT){s.has_key=true;s.key_low=p.memory.load(desc+64,32)&0xffffffu;s.key_high=p.memory.load(desc+68,32)&0xffffffu;}
            s.caps=(caps&~DDSCAPS_VIDEOMEMORY)|DDSCAPS_SYSTEMMEMORY|DDSCAPS_OFFSCREENPLAIN;
        }
        const U32 at=make(Kind::surface);objects.at(at).surface=s;p.memory.store(out,at,32);return HR_DD_OK;
    }
    void install();
};

void SoftDraw::install(){
    p.register_api("ddraw.dll","DirectDrawCreate",3,[this](Process&){if(arg(2))stop("COM aggregation");const U32 out=arg(1);p.memory.store(out,make(Kind::draw),32);return HR_DD_OK;});
    p.register_api("ddraw.dll","DirectDrawCreateEx",4,[this](Process&)->U32{stop("DirectDrawCreateEx (DirectDraw 7) is not modelled by the software backend");});
    p.register_api("ddraw.dll","DirectDrawEnumerateExA",3,[this](Process&)->U32{stop("DirectDrawEnumerateExA not modelled");});
    // IUnknown for every interface.
    for(Kind k:{Kind::draw,Kind::draw2,Kind::surface,Kind::clipper}) {
        method(k,0,3,[this,k]{
            auto& o=obj(arg(0),k);const U32 first=p.memory.load(arg(1),32);const U32 out=arg(2);
            if(k==Kind::draw || k==Kind::draw2){
                if(first==IID_DD1 || first==IID_DD2){++o.refs;const U32 at=p.allocate_small(8);p.memory.store(at,vtable(first==IID_DD2?Kind::draw2:Kind::draw),32);p.memory.store(at+4,0,32);
                    objects.emplace(at,Object{first==IID_DD2?Kind::draw2:Kind::draw});p.memory.store(out,at,32);return HR_DD_OK;}
            } else if(k==Kind::surface && (first==IID_DDS1 || first==IID_DDS2 || first==IID_DDS3)){++o.refs;p.memory.store(out,arg(0),32);return HR_DD_OK;}
            p.memory.store(out,0,32);return HR_E_NOINTERFACE;});
        method(k,1,1,[this,k]{return ++obj(arg(0),k).refs;});
        method(k,2,1,[this,k]{auto& o=obj(arg(0),k);if(o.refs)--o.refs;const U32 left=o.refs;
            // A surface whose last reference goes away gives its pixels and object back.
            if(!left && k==Kind::surface){
                auto& sf=o.surface;
#ifdef _WIN32
                if(sf.dc_token){p.gui()->forget_dc(sf.dc_token);HDC dc=reinterpret_cast<HDC>(sf.dc_native);SelectObject(dc,reinterpret_cast<HGDIOBJ>(sf.dc_old));DeleteDC(dc);DeleteObject(reinterpret_cast<HGDIOBJ>(sf.dc_bitmap));}
#endif
                if(sf.clipper){auto c=objects.find(sf.clipper);if(c!=objects.end() && c->second.refs)--c->second.refs;}
                if(sf.pixels && !sf.primary)p.release_bytes(sf.pixels);
                const U32 at=arg(0);objects.erase(at);p.release_bytes(at);
            }
            return left;});
    }
    for(Kind k:{Kind::draw,Kind::draw2}) {
        method(k,4,4,[this]{const U32 at=make(Kind::clipper);p.memory.store(arg(2),at,32);return HR_DD_OK;});                 // CreateClipper
        method(k,6,4,[this]{if(arg(3))stop("aggregated surface");return create_surface(arg(1),arg(2));});                // CreateSurface
        method(k,11,3,[this]{for(U32 at:{arg(1),arg(2)})if(at){const U32 size=p.memory.load(at,32);for(U32 o=4;o<size;o+=4)p.memory.store(at+o,0,32);}return HR_DD_OK;}); // GetCaps
        method(k,12,2,[this]{Surface s;
#ifdef _WIN32
            s.width=U32(GetSystemMetrics(SM_CXSCREEN));s.height=U32(GetSystemMetrics(SM_CYSCREEN));
#else
            s.width=1280;s.height=720;
#endif
            s.pitch=s.width*4;s.caps=0;write_desc(arg(1),s,0);return HR_DD_OK;});                                          // GetDisplayMode
        method(k,20,3,[this]{cooperative_hwnd=arg(1);if(arg(2)&~U32(0x8|0x800))stop("only DDSCL_NORMAL is modelled (flags "+hex(arg(2))+")");return HR_DD_OK;}); // SetCooperativeLevel
        method(k,22,3,[this]{return HR_DD_OK;});                                                                              // WaitForVerticalBlank
        method(k,10,1,[this]{return HR_DD_OK;});                                                                              // FlipToGDISurface
    }
    method(Kind::draw2,23,4,[this]{if(arg(2))p.memory.store(arg(2),256u<<20,32);if(arg(3))p.memory.store(arg(3),200u<<20,32);return HR_DD_OK;}); // GetAvailableVidMem
    // Clipper
    method(Kind::clipper,8,3,[this]{obj(arg(0),Kind::clipper).hwnd=arg(2);return HR_DD_OK;});    // SetHWnd
    method(Kind::clipper,4,2,[this]{p.memory.store(arg(1),obj(arg(0),Kind::clipper).hwnd,32);return HR_DD_OK;}); // GetHWnd
    method(Kind::clipper,6,2,[this]{p.memory.store(arg(1),0,32);return HR_DD_OK;});              // IsClipListChanged
    // Surface
    method(Kind::surface,5,6,[this]{return blt(arg(0),arg(1),arg(2),arg(3),arg(4),arg(5));});
    method(Kind::surface,7,6,[this]{return bltfast(arg(0),arg(1),arg(2),arg(3),arg(4),arg(5));});
    method(Kind::surface,13,2,[this]{return HR_DD_OK;});                                          // GetBltStatus
    method(Kind::surface,14,2,[this]{p.memory.store(arg(1),obj(arg(0),Kind::surface).surface.caps,32);return HR_DD_OK;}); // GetCaps
    method(Kind::surface,15,2,[this]{const U32 c=obj(arg(0),Kind::surface).surface.clipper;p.memory.store(arg(1),c,32);return c?HR_DD_OK:0x887600d1u;}); // GetClipper
    method(Kind::surface,16,3,[this]{auto& s=obj(arg(0),Kind::surface).surface;if(arg(1)!=DDCKEY_SRCBLT || !s.has_key)return 0x887600d8u;p.memory.store(arg(2),s.key_low,32);p.memory.store(arg(2)+4,s.key_high,32);return HR_DD_OK;}); // GetColorKey
    method(Kind::surface,18,2,[this]{return HR_DD_OK;});                                          // GetFlipStatus
    method(Kind::surface,21,2,[this]{write_pixel_format(arg(1),obj(arg(0),Kind::surface).surface);return HR_DD_OK;}); // GetPixelFormat
    method(Kind::surface,22,2,[this]{write_desc(arg(1),obj(arg(0),Kind::surface).surface,0);return HR_DD_OK;});         // GetSurfaceDesc
    method(Kind::surface,24,1,[this]{obj(arg(0),Kind::surface);return HR_DD_OK;});              // IsLost
    method(Kind::surface,25,5,[this]{                                                         // Lock
        auto& s=obj(arg(0),Kind::surface).surface;if(s.primary)stop("Lock of the primary surface (direct screen access) is not modelled");
        auto r=read_rect(arg(1),s);if(!clip(r,s))return HR_DDERR_INVALIDPARAMS;
        write_desc(arg(2),s,s.pixels+U32(r.t)*s.pitch+U32(r.l)*4);++locks;return HR_DD_OK;});
    method(Kind::surface,17,2,[this]{                                                         // GetDC
        if(p.options.portable_gui){auto& s=obj(arg(0),Kind::surface).surface;if(s.primary)stop("GetDC on the primary surface");if(s.dc_token)return 0x8876021cu;
            s.dc_token=p.gui()->adopt_surface_dc(s.pixels,s.pitch,s.width,s.height);p.memory.store(arg(1),s.dc_token,32);return HR_DD_OK;}
#ifdef _WIN32
        auto& s=obj(arg(0),Kind::surface).surface;if(s.primary)stop("GetDC on the primary surface");if(s.dc_token)return 0x8876021cu; // DDERR_DCALREADYCREATED
        BITMAPINFO info{};info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);info.bmiHeader.biWidth=LONG(s.width);info.bmiHeader.biHeight=-LONG(s.height);info.bmiHeader.biPlanes=1;info.bmiHeader.biBitCount=32;info.bmiHeader.biCompression=BI_RGB;
        void* bits=nullptr;HBITMAP bitmap=CreateDIBSection(nullptr,&info,DIB_RGB_COLORS,&bits,nullptr,0);if(!bitmap)stop("CreateDIBSection failed");
        HDC dc=CreateCompatibleDC(nullptr);HGDIOBJ old=SelectObject(dc,bitmap);
        for(U32 y=0;y<s.height;++y)p.memory.copy_out(s.pixels+y*s.pitch,std::span(static_cast<std::uint8_t*>(bits)+std::size_t(y)*s.width*4,std::size_t(s.width)*4));
        s.dc_native=reinterpret_cast<std::uintptr_t>(dc);s.dc_bitmap=reinterpret_cast<std::uintptr_t>(bitmap);s.dc_old=reinterpret_cast<std::uintptr_t>(old);s.dc_bits=bits;
        s.dc_token=p.gui()->adopt_dc(s.dc_native);p.memory.store(arg(1),s.dc_token,32);return HR_DD_OK;
#else
        stop("surface GetDC needs a host GDI");
#endif
    });
    method(Kind::surface,26,2,[this]{                                                         // ReleaseDC
        if(p.options.portable_gui){auto& s=obj(arg(0),Kind::surface).surface;if(!s.dc_token || arg(1)!=s.dc_token)return HR_DDERR_INVALIDPARAMS;p.gui()->forget_dc(s.dc_token);s.dc_token=0;return HR_DD_OK;}
#ifdef _WIN32
        auto& s=obj(arg(0),Kind::surface).surface;if(!s.dc_token || arg(1)!=s.dc_token)return HR_DDERR_INVALIDPARAMS;
        GdiFlush();for(U32 y=0;y<s.height;++y)p.memory.copy_in(s.pixels+y*s.pitch,std::span(static_cast<const std::uint8_t*>(s.dc_bits)+std::size_t(y)*s.width*4,std::size_t(s.width)*4));
        p.gui()->forget_dc(s.dc_token);HDC dc=reinterpret_cast<HDC>(s.dc_native);SelectObject(dc,reinterpret_cast<HGDIOBJ>(s.dc_old));DeleteDC(dc);DeleteObject(reinterpret_cast<HGDIOBJ>(s.dc_bitmap));
        s.dc_native=s.dc_bitmap=s.dc_old=0;s.dc_bits=nullptr;s.dc_token=0;return HR_DD_OK;
#else
        return HR_DDERR_INVALIDPARAMS;
#endif
    });
    method(Kind::surface,27,1,[this]{return HR_DD_OK;});                                         // Restore
    method(Kind::surface,28,2,[this]{obj(arg(0),Kind::surface).surface.clipper=arg(1);if(arg(1))++obj(arg(1),Kind::clipper).refs;return HR_DD_OK;}); // SetClipper
    method(Kind::surface,29,3,[this]{auto& s=obj(arg(0),Kind::surface).surface;if((arg(1)&~0x1u)!=DDCKEY_SRCBLT)stop("only source-blit colour keys are modelled");
        if(!arg(2)){s.has_key=false;return HR_DD_OK;}s.has_key=true;s.key_low=p.memory.load(arg(2),32)&0xffffffu;s.key_high=(arg(1)&1u)?p.memory.load(arg(2)+4,32)&0xffffffu:s.key_low;return HR_DD_OK;}); // SetColorKey
    method(Kind::surface,32,2,[this]{obj(arg(0),Kind::surface);return HR_DD_OK;});              // Unlock
    method(Kind::surface,37,2,[this]{return HR_DD_OK;});                                         // PageLock
    method(Kind::surface,38,2,[this]{return HR_DD_OK;});                                         // PageUnlock
    register_methods();
}
}
std::unique_ptr<DirectDrawBackend> install_soft_directdraw(Process& p){return std::make_unique<SoftDraw>(p);}
// Shared host presentation: draws a BGRX image into a guest window's client
// area (client coordinates). Movies and DirectDraw both go through here.
void frame_snapshot_poll(){frame_canvas::snapshot_if_requested();}
void frame_snapshot_poll(const std::vector<std::uint32_t>& pixels,unsigned width,unsigned height){frame_canvas::snapshot_if_requested(pixels,width,height);}
void host_present(Process& p,U32 hwnd_token,int x,int y,int w,int h,const std::uint32_t* bgrx,unsigned sw,unsigned sh){
    if(p.options.portable_gui){(void)hwnd_token;frame_canvas::draw(x,y,w,h,bgrx,sw,sh);if(auto* host=platform_host())host->present(frame_canvas::pixels.data(),frame_canvas::width,frame_canvas::height);return;}
#ifdef _WIN32
    HWND window=reinterpret_cast<HWND>(p.gui()->native_window(hwnd_token));if(!window)return;
    BITMAPINFO info{};info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);info.bmiHeader.biWidth=LONG(sw);info.bmiHeader.biHeight=-LONG(sh);info.bmiHeader.biPlanes=1;info.bmiHeader.biBitCount=32;info.bmiHeader.biCompression=BI_RGB;
    HDC dc=GetDC(window);SetStretchBltMode(dc,COLORONCOLOR);StretchDIBits(dc,x,y,w,h,0,0,int(sw),int(sh),bgrx,&info,DIB_RGB_COLORS,SRCCOPY);ReleaseDC(window,dc);
    frame_canvas::draw(x,y,w,h,bgrx,sw,sh);
#else
    (void)p;(void)hwnd_token;(void)x;(void)y;(void)w;(void)h;(void)bgrx;(void)sw;(void)sh;
#endif
}
}
