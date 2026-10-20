// Portable USER32/GDI32 for hosts without Win32 (Android) and for testing
// that path on Windows (--portable-gui). Windows, the message queue, timers,
// device contexts, fonts and menus exist only as guest-visible tokens and
// guest-memory structures; the PlatformHost shows the client canvas and
// supplies input. Each guest window sits at the virtual screen origin, so
// screen and client coordinates coincide. Glyphs come from TrueType files
// rendered with stb_truetype, with GDI's cell metrics (usWinAscent/Descent).
#include "winrecomp/gui.hpp"
#include "winrecomp/directdraw.hpp"
#include "winrecomp/platform.hpp"
#include "winrecomp/process.hpp"
#include "winrecomp/resources.hpp"
#include "winrecomp/text.hpp"
#include "winrecomp/companion.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <filesystem>
#include <memory>
#include <sstream>
#include <vector>
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"
namespace wr {
namespace {
std::unique_ptr<PlatformHost>& host_slot(){static std::unique_ptr<PlatformHost> h;return h;}
}
void set_platform_host(std::unique_ptr<PlatformHost> host){host_slot()=std::move(host);}
PlatformHost* platform_host(){return host_slot().get();}

std::string text::u16_to_cp932(const std::u16string& w){
    static const auto reverse=[]{std::map<char16_t,std::uint16_t> m;
        for(unsigned b=0;b<256;++b)if(cp932::single[b])m.emplace(char16_t(cp932::single[b]),std::uint16_t(b));
        for(unsigned l=0;l<256;++l)if(cp932::lead(std::uint8_t(l)))for(unsigned t=0x40;t<=0xFC;++t){const auto c=cp932::pair[cp932::lead_index(std::uint8_t(l))][t-0x40];if(c)m.emplace(char16_t(c),std::uint16_t((l<<8)|t));}
        return m;}();
    std::string out;
    for(char16_t c:w){auto it=reverse.find(c);if(it==reverse.end()){out.push_back('?');continue;}if(it->second>0xff)out.push_back(char(it->second>>8));out.push_back(char(it->second&0xff));}
    return out;
}

namespace {
constexpr U32 WM_CREATE_=0x01,WM_DESTROY_=0x02,WM_MOVE_=0x03,WM_SIZE_=0x05,WM_ACTIVATE_=0x06,WM_SETFOCUS_=0x07,WM_SETTEXT_=0x0C,WM_GETTEXT_=0x0D,WM_GETTEXTLENGTH_=0x0E,
    WM_CLOSE_=0x10,WM_QUIT_=0x12,WM_ERASEBKGND_=0x14,WM_SHOWWINDOW_=0x18,WM_ACTIVATEAPP_=0x1C,WM_SETCURSOR_=0x20,WM_MOUSEACTIVATE_=0x21,WM_NCCREATE_=0x81,WM_NCDESTROY_=0x82,
    WM_NCHITTEST_=0x84,WM_KEYDOWN_=0x100,WM_KEYUP_=0x101,WM_CHAR_=0x102,WM_SYSKEYDOWN_=0x104,WM_SYSCOMMAND_=0x112,WM_TIMER_=0x113,WM_MOUSEMOVE_=0x200,WM_LBUTTONDOWN_=0x201,
    WM_LBUTTONUP_=0x202,WM_RBUTTONDOWN_=0x204,WM_RBUTTONUP_=0x205,WM_MBUTTONDOWN_=0x207,WM_MBUTTONUP_=0x208;
U32 arg(Process& p,unsigned n){return p.argument(n);}
std::int32_t s32(U32 v){return std::int32_t(v);}

struct WindowClass { U32 style{},proc{},extra{},instance{},icon{},cursor{},brush{},atom{};std::string name; };
struct Window { U32 id{},proc{},style{},ex_style{},instance{},parent{},menu_id{},user{};int w{},h{};bool visible{},shown_once{};std::string title;const WindowClass* cls{};std::map<std::int32_t,U32> extra; };
struct Timer { U32 hwnd{},id{},proc{},period{};std::chrono::steady_clock::time_point due; };
struct Msg { U32 hwnd{},message{},wp{},lp{}; };

struct FontFile { std::vector<std::uint8_t> data; };
struct FontFace {
    stbtt_fontinfo info{};std::shared_ptr<FontFile> file;float scale{};int ascent{},descent{},internal{},ave{},maxw{};bool proportional{};
};
struct Font { std::string face;std::int32_t height{},weight{};U32 italic{},charset{},pitch{};std::shared_ptr<FontFace> f; };
struct Pen { U32 color{};int width{1}; };
struct Dc { U32 pixels{},pitch{},w{},h{};U32 font{},pen{},brush{};int bkmode{2};U32 text_color{0},bk_color{0xffffff};int cx{},cy{};U32 window{};bool surface{}; };
struct MenuItem { U32 id{},flags{};std::u16string text;U32 sub{}; };
struct Menu { std::vector<MenuItem> items; };
struct Glyph { int bw{},bh{},ox{},oy{},adv{};std::vector<std::uint8_t> gray; };   // gray 0..255, bw*bh

class PortableGui final : public GuiBackend {
    Process& p;
    std::map<std::string,WindowClass> classes;U32 next_atom{0xC000};
    std::map<U32,Window> windows;U32 next_window{0xb0000040};U32 focus{},capture{};
    std::deque<Msg> queue;std::vector<Timer> timers;
    std::array<std::uint8_t,256> keys{};int cursor_x{},cursor_y{};int cursor_count{0};U32 cursor{};
    // GDI objects share one token space.
    std::map<U32,Font> fonts;std::map<U32,Pen> pens;std::map<U32,Dc> dcs;std::map<U32,U32> stock;std::set<U32> brushes;U32 next_gdi{0xb2000000};
    std::map<std::string,std::shared_ptr<FontFile>> files;std::vector<std::string> private_fonts;
    std::map<std::tuple<U32,U32,U32,U32>,Glyph> glyphs;   // font, code, glyph-index flag, MAT2 scale (16.16 x/y packed)
    std::map<U32,Menu> menus;U32 next_menu{0xb3000000};
    std::uint64_t dispatched{},callbacks{},presented{};
    int screen_w{1024},screen_h{768};
public:
    explicit PortableGui(Process& q):p(q){install();}
    void shutdown() noexcept override{}
    std::string report() const override{std::ostringstream o;o<<"{\"backend\":\"portable\",\"windows\":"<<windows.size()<<",\"messages_dispatched\":"<<dispatched<<",\"window_callbacks\":"<<callbacks<<"}";return o.str();}
    std::uintptr_t native_window(std::uint32_t) override{return 0;}
    std::uint32_t adopt_surface_dc(std::uint32_t pixels,std::uint32_t pitch,std::uint32_t w,std::uint32_t h) override{
        const U32 t=gdi_token();Dc d;d.pixels=pixels;d.pitch=pitch;d.w=w;d.h=h;d.surface=true;dcs[t]=d;return t;}
    void forget_dc(std::uint32_t t) override{dcs.erase(t);}
private:
    [[noreturn]] void stop(const std::string& why){throw GuestFault(FaultKind::unsupported,p.cpu.eip,"portable GUI: "+why);}
    U32 gdi_token(){const U32 t=next_gdi;next_gdi+=4;return t;}
    Window* window(U32 h){auto it=windows.find(h);return it==windows.end()?nullptr:&it->second;}
    U32 call(const Window& w,U32 message,U32 wp,U32 lp){++callbacks;const std::array<U32,4> a{w.id,message,wp,lp};return p.callback(w.proc,a);}
    U32 send(U32 hwnd,U32 message,U32 wp,U32 lp){auto* w=window(hwnd);if(!w)return 0;return call(*w,message,wp,lp);}
    void post(U32 hwnd,U32 message,U32 wp,U32 lp){queue.push_back({hwnd,message,wp,lp});}
    U32 main_window() const{for(const auto& [id,w]:windows)if(!w.parent)return id;return 0;}
    U32 mouse_flags() const{return (keys[1]&0x80?1u:0u)|(keys[2]&0x80?2u:0u)|(keys[0x10]&0x80?4u:0u)|(keys[0x11]&0x80?8u:0u)|(keys[4]&0x80?0x10u:0u);}
    static U32 point(int x,int y){return (U32(std::uint16_t(std::int16_t(x))))|(U32(std::uint16_t(std::int16_t(y)))<<16);}
    void set_key(unsigned vk,bool down){if(vk>255)return;if(down){if(!(keys[vk]&0x80))keys[vk]^=1;keys[vk]|=0x80;}else keys[vk]&=0x7f;}
    // Host input -> guest messages (and the polled key/cursor state).
    void click(int x,int y,unsigned button){
        const U32 target=main_window();const unsigned vk=button==0?1:2;cursor_x=x;cursor_y=y;
        post(target,WM_MOUSEMOVE_,mouse_flags(),point(x,y));set_key(vk,true);post(target,button==0?WM_LBUTTONDOWN_:WM_RBUTTONDOWN_,mouse_flags(),point(x,y));
        pending_release=vk;release_x=x;release_y=y;release_at=std::chrono::steady_clock::now()+std::chrono::milliseconds(80);
    }
    U32 pending_menu_command{};std::chrono::steady_clock::time_point pending_menu_until{};
    unsigned pending_release{};int release_x{},release_y{};std::chrono::steady_clock::time_point release_at{};
    // Companion-display requests; a synthetic click releases on the next pump so a polling guest sees it held.
    void companion_actions(){
        if(pending_release){if(std::chrono::steady_clock::now()<release_at)return;const unsigned vk=pending_release;pending_release=0;set_key(vk,false);post(main_window(),vk==1?WM_LBUTTONUP_:WM_RBUTTONUP_,mouse_flags(),point(release_x,release_y));return;}
        int a;if(!companion_take(a))return;
        // Menu commands go through the game's own popup menu: open it with a right click and
        // let TrackPopupMenu answer with the pending id (the game uses TPM_RETURNCMD).
        if(a>0){pending_menu_command=U32(a);pending_menu_until=std::chrono::steady_clock::now()+std::chrono::seconds(2);click(400,300,1);}
        else if(a==companion_click)click(cursor_x,cursor_y,0);
        else if(a==companion_right_click)click(cursor_x,cursor_y,1);
        else if(a==companion_skip_on){set_key(0x11,true);post(main_window(),WM_KEYDOWN_,0x11,1);}
        else if(a==companion_skip_off){set_key(0x11,false);post(main_window(),WM_KEYUP_,0x11,0xC0000001u);}
        else if(a<=-1000000){const int v=-(a+1000000);click(v/1000,v%1000,0);}
    }
    void pump_host(){
        companion_actions();
        auto* host=platform_host();if(!host)return;HostEvent e;
        while(host->poll(e)){
            const U32 target=capture?capture:(focus?focus:main_window());
            static const bool trace=std::getenv("WINRECOMP_TRACE_INPUT")!=nullptr;
            if(trace)std::fprintf(stderr,"[input] kind=%d x=%d y=%d button=%u vk=%u target=%08x\n",int(e.kind),e.x,e.y,e.button,e.vk,target);
            switch(e.kind){
            case HostEvent::quit:post(main_window(),WM_CLOSE_,0,0);break;
            case HostEvent::mouse_move:cursor_x=e.x;cursor_y=e.y;post(target,WM_MOUSEMOVE_,mouse_flags(),point(e.x,e.y));break;
            case HostEvent::mouse_down:case HostEvent::mouse_up:{
                const bool down=e.kind==HostEvent::mouse_down;cursor_x=e.x;cursor_y=e.y;
                const unsigned vk=e.button==0?1:e.button==1?2:4;set_key(vk,down);
                const U32 msg=e.button==0?(down?WM_LBUTTONDOWN_:WM_LBUTTONUP_):e.button==1?(down?WM_RBUTTONDOWN_:WM_RBUTTONUP_):(down?WM_MBUTTONDOWN_:WM_MBUTTONUP_);
                post(target,WM_MOUSEMOVE_,mouse_flags(),point(e.x,e.y));post(target,msg,mouse_flags(),point(e.x,e.y));break;}
            case HostEvent::key_down:set_key(e.vk,true);post(target,WM_KEYDOWN_,e.vk,1);break;
            case HostEvent::key_up:set_key(e.vk,false);post(target,WM_KEYUP_,e.vk,0xC0000001u);break;
            }
        }
    }
    bool next_message(Msg& out,U32 hwnd,U32 lo,U32 hi,bool remove){
        pump_host();
        auto matches=[&](const Msg& m){if(hwnd && m.hwnd!=hwnd && m.message!=WM_QUIT_)return false;if(!lo && !hi)return true;return m.message>=lo && m.message<=hi;};
        for(auto it=queue.begin();it!=queue.end();++it)if(matches(*it)){out=*it;if(remove)queue.erase(it);return true;}
        const auto now=std::chrono::steady_clock::now();
        for(auto& t:timers)if(now>=t.due){Msg m{t.hwnd,WM_TIMER_,t.id,t.proc};if(!matches(m))continue;if(remove)t.due=now+std::chrono::milliseconds(t.period);out=m;return true;}
        return false;
    }
    void write_msg(U32 at,const Msg& m){
        const U32 time=U32(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        const std::array<U32,7> v{m.hwnd,m.message,m.wp,m.lp,time,U32(cursor_x),U32(cursor_y)};for(unsigned i=0;i<7;++i)p.memory.store(at+i*4,v[i],32);
    }
    U32 default_proc(U32 hwnd,U32 m,U32 w,U32 l){
        auto* win=window(hwnd);
        switch(m){
        case WM_NCCREATE_:return 1;
        case WM_CLOSE_:destroy(hwnd);return 0;
        case WM_SYSCOMMAND_:if((w&0xfff0)==0xF060)post(hwnd,WM_CLOSE_,0,0);return 0;
        case WM_ERASEBKGND_:return 1;
        case WM_NCHITTEST_:return 1;
        case WM_MOUSEACTIVATE_:return 1;
        case WM_SETCURSOR_:return 0;
        case WM_SETTEXT_:if(win)win->title=l?p.read_string(l,4096):std::string();return 1;
        case WM_GETTEXT_:{if(!win || !w)return 0;auto t=win->title;if(t.size()>=w)t.resize(w-1);std::vector<std::uint8_t> v(t.begin(),t.end());v.push_back(0);p.memory.copy_in(l,v);return U32(t.size());}
        case WM_GETTEXTLENGTH_:return win?U32(win->title.size()):0;
        default:return 0;
        }
    }
    void destroy(U32 hwnd){
        auto* w=window(hwnd);if(!w)return;
        for(auto& [id,c]:windows)if(c.parent==hwnd)destroy(id);
        call(*w,WM_DESTROY_,0,0);call(*w,WM_NCDESTROY_,0,0);
        timers.erase(std::remove_if(timers.begin(),timers.end(),[&](const Timer& t){return t.hwnd==hwnd;}),timers.end());
        if(focus==hwnd)focus=0;windows.erase(hwnd);
    }
    void show(Window& w,bool visible){
        if(visible==w.visible)return;w.visible=visible;call(w,WM_SHOWWINDOW_,visible?1:0,0);
        if(visible && !w.shown_once && !w.parent){w.shown_once=true;focus=w.id;call(w,WM_ACTIVATEAPP_,1,0);call(w,WM_ACTIVATE_,1,0);call(w,WM_SETFOCUS_,0,0);}
    }
    void resize(Window& w,int cw,int ch){if(cw==w.w && ch==w.h)return;w.w=cw;w.h=ch;call(w,WM_SIZE_,0,U32(std::uint16_t(cw))|(U32(std::uint16_t(ch))<<16));}
    // ---- fonts -------------------------------------------------------------------------
    std::shared_ptr<FontFile> load_file(const std::string& path){
        if(auto it=files.find(path);it!=files.end())return it->second;
        std::ifstream in(path,std::ios::binary);if(!in)return nullptr;
        auto f=std::make_shared<FontFile>();f->data.assign(std::istreambuf_iterator<char>(in),{});files[path]=f;return f;
    }
    // Finds the TTC member whose family name matches (UTF-8 or the guest's CP932-decoded name).
    static int face_index(const FontFile& f,const std::string& face_utf8){
        const int count=std::max(1,stbtt_GetNumberOfFonts(f.data.data()));
        for(int i=0;i<count;++i){
            const int off=stbtt_GetFontOffsetForIndex(f.data.data(),i);if(off<0)continue;stbtt_fontinfo info;if(!stbtt_InitFont(&info,f.data.data(),off))continue;
            int len=0;for(int lang:{0x411,0x409}){const char* name=stbtt_GetFontNameString(&info,&len,3,1,lang,1);if(!name)continue;
                std::u16string n;for(int k=0;k+1<len;k+=2)n.push_back(char16_t((std::uint8_t(name[k])<<8)|std::uint8_t(name[k+1])));
                if(text::u16_to_utf8(n)==face_utf8)return i;}
        }
        return -1;
    }
    std::shared_ptr<FontFace> face_for(Font& font){
        if(font.f)return font.f;
        const std::string want=text::cp932_to_utf8(font.face);
        std::shared_ptr<FontFile> file;int index=-1;
        for(const auto& path:private_fonts)if(auto f=load_file(path)){const int i=face_index(*f,want);if(i>=0){file=f;index=i;break;}}
        if(!file){
            auto* host=platform_host();int hint=0;const std::string path=host?host->font_file(want,hint):std::string();
            file=path.empty()?nullptr:load_file(path);if(!file)stop("no font file for face '"+want+"'");
            index=face_index(*file,want);if(index<0)index=hint;
        }
        auto ff=std::make_shared<FontFace>();ff->file=file;
        const int off=stbtt_GetFontOffsetForIndex(file->data.data(),index);if(off<0 || !stbtt_InitFont(&ff->info,file->data.data(),off))stop("bad font file for '"+want+"'");
        const auto* d=file->data.data()+off;
        const U32 os2=stbtt__find_table(file->data.data(),U32(off),"OS/2"),head=stbtt__find_table(file->data.data(),U32(off),"head"),hhea=stbtt__find_table(file->data.data(),U32(off),"hhea");(void)d;
        auto* base=file->data.data();
        const int em=head?ttUSHORT(base+head+18):1000;
        int win_ascent=0,win_descent=0,avg=em/2;
        if(os2){avg=ttSHORT(base+os2+2);win_ascent=ttUSHORT(base+os2+74);win_descent=ttUSHORT(base+os2+76);}
        if(!win_ascent){int a,dd,g;stbtt_GetFontVMetrics(&ff->info,&a,&dd,&g);win_ascent=a;win_descent=-dd;}
        const int max_adv=hhea?ttUSHORT(base+hhea+10):em;
        // GDI: positive height = cell height (ascent+descent); negative = em height.
        const double cell=font.height>0?font.height:font.height<0?-double(font.height)*(win_ascent+win_descent)/em:16.0*(win_ascent+win_descent)/em;
        ff->scale=float(cell/(win_ascent+win_descent));
        ff->ascent=int(std::lround(win_ascent*ff->scale));ff->descent=int(std::lround(cell))-ff->ascent;
        ff->internal=int(std::lround(cell-em*ff->scale));ff->ave=int(std::lround(avg*ff->scale));ff->maxw=int(std::lround(max_adv*ff->scale));
        ff->proportional=want.find("\xEF\xBC\xB0")!=std::string::npos || want.find(" P")!=std::string::npos;   // "Ｐ" / " P"
        font.f=ff;return ff;
    }
    Font& dc_font(U32 hdc){
        auto& d=dc(hdc);if(!d.font || !fonts.contains(d.font)){d.font=stock_object(13);}   // SYSTEM_FONT
        return fonts.at(d.font);
    }
    const Glyph& glyph(U32 hdc,U32 code,bool index,float mx=1,float my=1){
        Font& font=dc_font(hdc);auto ff=face_for(font);const auto key=std::tuple<U32,U32,U32,U32>{dc(hdc).font,code,index?1u:0u,(U32(std::lround(mx*256))<<16)|U32(std::lround(my*256))};
        const float sx=ff->scale*mx,sy=ff->scale*my;
        if(auto it=glyphs.find(key);it!=glyphs.end())return it->second;
        const int g=index?int(code):stbtt_FindGlyphIndex(&ff->info,int(text::decode_char(text_code_page(p.options),code)));
        Glyph out;int adv=0,lsb=0;stbtt_GetGlyphHMetrics(&ff->info,g,&adv,&lsb);out.adv=int(std::lround(adv*sx));
        // MS Gothic-style monospace: half-width ASCII/katakana are half the em; keep the font's advance.
        int x0,y0,x1,y1;stbtt_GetGlyphBitmapBox(&ff->info,g,sx,sy,&x0,&y0,&x1,&y1);
        out.bw=std::max(0,x1-x0);out.bh=std::max(0,y1-y0);out.ox=x0;out.oy=-y0;
        if(out.bw && out.bh){out.gray.assign(std::size_t(out.bw)*out.bh,0);stbtt_MakeGlyphBitmap(&ff->info,out.gray.data(),out.bw,out.bh,out.bw,sx,sy,g);
            if(font.weight>=600){for(int y=0;y<out.bh;++y)for(int x=out.bw-1;x>0;--x){auto& v=out.gray[std::size_t(y)*out.bw+x];v=std::uint8_t(std::max<int>(v,out.gray[std::size_t(y)*out.bw+x-1]));}}}
        return glyphs.emplace(key,std::move(out)).first->second;
    }
    Dc& dc(U32 h){auto it=dcs.find(h);if(it==dcs.end())stop("unknown DC "+hex(h));return it->second;}
    U32 stock_object(U32 index){
        if(auto it=stock.find(index);it!=stock.end())return it->second;
        const U32 t=gdi_token();
        if(index==10 || index==11 || index==12 || index==13 || index==14 || index==16 || index==17){Font f;f.face="\x82\x6c\x82\x72 \x83\x53\x83\x56\x83\x62\x83\x4e";f.height=-12;f.charset=128;fonts[t]=f;}   // "ＭＳ ゴシック"
        else if(index==6 || index==7 || index==8){Pen pen;pen.color=index==6?0xffffff:0;pens[t]=pen;}
        else brushes.insert(t);
        stock[index]=t;return t;
    }
    bool is_stock(U32 t) const{for(const auto& [k,v]:stock)if(v==t)return true;return false;}
    void put_pixel(Dc& d,int x,int y,U32 rgb,int alpha){
        if(!d.pixels || x<0 || y<0 || U32(x)>=d.w || U32(y)>=d.h || alpha<=0)return;
        const U32 at=d.pixels+U32(y)*d.pitch+U32(x)*4;const U32 bgr=((rgb&0xff)<<16)|(rgb&0xff00)|((rgb>>16)&0xff);
        if(alpha>=255){p.memory.store(at,bgr,32);return;}
        const U32 old=p.memory.load(at,32);U32 out=0;
        for(int c=0;c<3;++c){const int s=(bgr>>(c*8))&0xff,o=(old>>(c*8))&0xff;out|=U32((s*alpha+o*(255-alpha))/255)<<(c*8);}
        p.memory.store(at,out,32);
    }
    // ---- menus (resource templates; popups are not shown by the portable host yet) -----
    U32 parse_menu(std::span<const std::uint8_t> b,std::size_t& at,bool& end){
        const U32 t=next_menu;next_menu+=4;menus[t];
        for(;;){
            if(at+2>b.size())break;const U32 flags=b[at]|(b[at+1]<<8);at+=2;MenuItem item;item.flags=flags&~0x80u;
            if(!(flags&0x10)){if(at+2>b.size())break;item.id=b[at]|(b[at+1]<<8);at+=2;}
            while(at+2<=b.size()){const char16_t c=char16_t(b[at]|(b[at+1]<<8));at+=2;if(!c)break;item.text.push_back(c);}
            if(flags&0x10){bool sub_end=false;item.sub=parse_menu(b,at,sub_end);}
            if(!item.sub && !item.id && item.text.empty())item.flags|=0x800;   // template separators are empty id-0 items
            menus[t].items.push_back(item);
            if(flags&0x80)break;
        }
        end=true;return t;
    }
    MenuItem* menu_item(U32 menu,U32 item,bool by_position){
        auto it=menus.find(menu);if(it==menus.end())return nullptr;auto& items=it->second.items;
        if(by_position)return item<items.size()?&items[item]:nullptr;
        for(auto& i:items){if(!i.sub && i.id==item)return &i;if(i.sub)if(auto* r=menu_item(i.sub,item,false))return r;}
        return nullptr;
    }
    // ---- overlay UI: runtime-drawn popups on top of the last frame ----------------------
    struct Canvas { std::vector<std::uint32_t> px;int w{},h{};
        void fill(int x,int y,int ww,int hh,U32 c){for(int yy=std::max(0,y);yy<std::min(h,y+hh);++yy)for(int xx=std::max(0,x);xx<std::min(w,x+ww);++xx)px[std::size_t(yy)*w+xx]=c;}
        void blend(int x,int y,U32 c,int a){if(x<0 || y<0 || x>=w || y>=h || a<=0)return;auto& d=px[std::size_t(y)*w+x];U32 o=0;for(int k=0;k<3;++k){const int s=(c>>(k*8))&0xff,t=(d>>(k*8))&0xff;o|=U32((s*a+t*(255-a))/255)<<(k*8);}d=o;}
        void frame(int x,int y,int ww,int hh,U32 c){fill(x,y,ww,1,c);fill(x,y+hh-1,ww,1,c);fill(x,y,1,hh,c);fill(x+ww-1,y,1,hh,c);}
    };
    struct UiGlyph { int bw{},bh{},ox{},oy{},adv{};std::vector<std::uint8_t> gray; };
    std::shared_ptr<FontFace> ui_font;std::map<char16_t,UiGlyph> ui_glyphs;int ui_px{16};
    FontFace& ui(){
        if(!ui_font){Font f;f.face="\x82\x6c\x82\x72 \x83\x53\x83\x56\x83\x62\x83\x4e";f.height=-ui_px;f.charset=128;ui_font=face_for(f);}   // "ＭＳ ゴシック"
        return *ui_font;
    }
    const UiGlyph& ui_glyph(char16_t c){
        if(auto it=ui_glyphs.find(c);it!=ui_glyphs.end())return it->second;
        auto& ff=ui();const int g=stbtt_FindGlyphIndex(&ff.info,c);UiGlyph out;int adv,lsb;stbtt_GetGlyphHMetrics(&ff.info,g,&adv,&lsb);out.adv=int(std::lround(adv*ff.scale));
        int x0,y0,x1,y1;stbtt_GetGlyphBitmapBox(&ff.info,g,ff.scale,ff.scale,&x0,&y0,&x1,&y1);out.bw=std::max(0,x1-x0);out.bh=std::max(0,y1-y0);out.ox=x0;out.oy=y0;
        if(out.bw && out.bh){out.gray.assign(std::size_t(out.bw)*out.bh,0);stbtt_MakeGlyphBitmap(&ff.info,out.gray.data(),out.bw,out.bh,out.bw,ff.scale,ff.scale,g);}
        return ui_glyphs.emplace(c,std::move(out)).first->second;
    }
    int text_width(const std::u16string& s){int w=0;for(char16_t c:s)w+=ui_glyph(c).adv;return w;}
    void draw_text(Canvas& cv,int x,int top,const std::u16string& s,U32 color){
        const int base=top+ui().ascent;
        for(char16_t c:s){const auto& g=ui_glyph(c);for(int y=0;y<g.bh;++y)for(int xx=0;xx<g.bw;++xx)cv.blend(x+g.ox+xx,base+g.oy+y,color,g.gray[std::size_t(y)*g.bw+xx]);x+=g.adv;}
    }
    // Menu label without '&' markers; the part after a tab is the accelerator text.
    static std::pair<std::u16string,std::u16string> label(const std::u16string& t){
        std::u16string a,b;bool tab=false;
        for(std::size_t i=0;i<t.size();++i){if(t[i]==u'&'){if(i+1<t.size() && t[i+1]==u'&'){(tab?b:a).push_back(u'&');++i;}continue;}if(t[i]==u'\t'){tab=true;continue;}(tab?b:a).push_back(t[i]);}
        return {a,b};
    }
    // Shows `menu` at (x,y) over the last frame and returns the chosen command id, or 0.
    U32 popup_menu(U32 menu,int x,int y){
        auto* host=platform_host();if(!host || frame_canvas::pixels.empty())return 0;
        if(!menus.contains(menu) || menus.at(menu).items.empty())return 0;
        struct Open { U32 menu;int x,y,w,h;std::vector<int> tops;int hover{-1}; };
        const int row=ui_px+10,sep=7,pad=4;std::vector<Open> open;
        const int cw=int(frame_canvas::width),ch=int(frame_canvas::height);
        auto layout=[&](U32 m,int px,int py){
            Open o{m,px,py,0,0,{}};auto& items=menus.at(m).items;int h=pad,w=0;
            for(const auto& it:items){o.tops.push_back(h);if(it.flags&0x800){h+=sep;continue;}auto [l,r]=label(it.text);w=std::max(w,text_width(l)+(r.empty()?0:text_width(r)+24));h+=row;}
            o.w=w+row+row;o.h=h+pad;o.x=std::clamp(px,0,std::max(0,cw-o.w));o.y=std::clamp(py,0,std::max(0,ch-o.h));return o;};
        open.push_back(layout(menu,x,y));
        auto hit=[&](int mx,int my,int& level,int& item){
            for(level=int(open.size())-1;level>=0;--level){auto& o=open[std::size_t(level)];if(mx<o.x || my<o.y || mx>=o.x+o.w || my>=o.y+o.h)continue;
                auto& items=menus.at(o.menu).items;item=-1;
                for(std::size_t i=0;i<items.size();++i){const int top=o.y+o.tops[i],bottom=top+((items[i].flags&0x800)?sep:row);if(my>=top && my<bottom && !(items[i].flags&0x800))item=int(i);}
                return true;}
            return false;};
        Canvas cv;U32 result=0;bool done=false,dirty=true;bool pressed[3]{};   // presses that began inside this menu loop
        while(!done){
            if(dirty){
                cv.px=frame_canvas::pixels;cv.w=cw;cv.h=ch;
                for(auto& o:open){
                    cv.fill(o.x+3,o.y+3,o.w,o.h,0x202020);cv.fill(o.x,o.y,o.w,o.h,0xf4f4f4);cv.frame(o.x,o.y,o.w,o.h,0x808080);
                    auto& items=menus.at(o.menu).items;
                    for(std::size_t i=0;i<items.size();++i){
                        const auto& it=items[i];const int top=o.y+o.tops[i];
                        if(it.flags&0x800){cv.fill(o.x+4,top+3,o.w-8,1,0xc0c0c0);continue;}
                        const bool gray=(it.flags&3)!=0,hot=int(i)==o.hover && !gray;
                        if(hot)cv.fill(o.x+2,top,o.w-4,row,0xd87438);
                        const U32 fg=gray?0x9a9a9a:hot?0xffffff:0x101010;auto [l,r]=label(it.text);
                        draw_text(cv,o.x+row,top+5,l,fg);if(!r.empty())draw_text(cv,o.x+o.w-row-text_width(r),top+5,r,fg);
                        if(it.flags&8){const int cx=o.x+row/2,cy=top+row/2;   // check mark, or a bullet for radio items
                            if(it.flags&0x200)cv.fill(cx-3,cy-3,6,6,fg);
                            else{for(int k=0;k<4;++k)cv.fill(cx-5+k,cy-1+k,2,2,fg);for(int k=0;k<7;++k)cv.fill(cx-1+k,cy+2-k,2,2,fg);}}
                        if(it.sub){const int ax=o.x+o.w-row/2-2,ay=top+row/2;for(int k=0;k<4;++k)cv.fill(ax+k,ay-3+k,1,7-2*k,fg);}
                    }
                }
                host->present(cv.px.data(),U32(cw),U32(ch));dirty=false;
            }
            {frame_snapshot_poll(cv.px,U32(cw),U32(ch));
            }
            HostEvent e;bool any=false;
            while(!done && host->poll(e)){
                any=true;int level=-1,item=-1;
                if(std::getenv("WINRECOMP_TRACE_INPUT"))std::fprintf(stderr,"[menu] event kind=%d x=%d y=%d button=%u\n",int(e.kind),e.x,e.y,e.button);
                if(e.kind==HostEvent::quit){post(main_window(),WM_CLOSE_,0,0);done=true;break;}
                if(e.kind==HostEvent::key_down && e.vk==0x1B){done=true;break;}
                if(e.kind!=HostEvent::mouse_move && e.kind!=HostEvent::mouse_down && e.kind!=HostEvent::mouse_up)continue;
                const bool inside=hit(e.x,e.y,level,item);
                if(std::getenv("WINRECOMP_TRACE_INPUT"))std::fprintf(stderr,"[menu] hit inside=%d level=%d item=%d open=%zu menu0=%d,%d,%d,%d\n",inside,level,item,open.size(),open[0].x,open[0].y,open[0].w,open[0].h);
                if(inside){
                    auto& o=open[std::size_t(level)];
                    if(o.hover!=item || int(open.size())>level+1){
                        const bool same_sub=int(open.size())>level+1 && o.hover==item;
                        o.hover=item;dirty=true;
                        if(!same_sub){open.resize(std::size_t(level)+1);
                            if(item>=0){const auto it=menus.at(o.menu).items[std::size_t(item)];if(it.sub && !(it.flags&3) && menus.contains(it.sub))open.push_back(layout(it.sub,open[std::size_t(level)].x+open[std::size_t(level)].w-4,open[std::size_t(level)].y+open[std::size_t(level)].tops[std::size_t(item)]));}}
                    }
                }
                const unsigned b=std::min(e.button,2u);
                if(e.kind!=HostEvent::mouse_move)set_key(b==0?1:b==1?2:4,e.kind==HostEvent::mouse_down);   // the guest polls button state
                if(e.kind==HostEvent::mouse_down)pressed[b]=true;
                if(e.kind==HostEvent::mouse_up){
                    if(!pressed[b])continue;   // release of the click that opened the menu
                    pressed[b]=false;
                    if(b!=0 || !inside){done=true;break;}   // right click, or a click outside, closes
                    if(item>=0){const auto& it=menus.at(open[std::size_t(level)].menu).items[std::size_t(item)];if(!(it.flags&3) && !it.sub){result=it.id;done=true;break;}}
                }
            }
            if(!done && !any)host->wait(16);
        }
        for(unsigned vk:{1u,2u,4u})set_key(vk,false);
        host->present(frame_canvas::pixels.data(),U32(cw),U32(ch));
        return result;
    }
    void install();
};

void PortableGui::install(){
    auto user=[&](const char* name,unsigned n,std::function<U32(Process&)> f){p.register_api("user32.dll",name,n,std::move(f));};
    auto gdi=[&](const char* name,unsigned n,std::function<U32(Process&)> f){p.register_api("gdi32.dll",name,n,std::move(f));};
    if(auto* host=platform_host()){(void)host;}
    // ---- classes and windows ---------------------------------------------------------
    for(bool ex:{false,true})user(ex?"RegisterClassExA":"RegisterClassA",1,[this,ex](Process& q){
        const U32 at=arg(q,0);const U32 o=ex?4:0;WindowClass c;
        c.style=q.memory.load(at+o,32);c.proc=q.memory.load(at+o+4,32);c.extra=q.memory.load(at+o+12,32);c.instance=q.memory.load(at+o+16,32);
        c.icon=q.memory.load(at+o+20,32);c.cursor=q.memory.load(at+o+24,32);c.brush=q.memory.load(at+o+28,32);
        const U32 name=q.memory.load(at+o+36,32);c.name=name<0x10000?"#"+std::to_string(name):q.read_string(name,256);
        c.atom=next_atom++;classes[c.name]=c;return c.atom;});
    user("CreateWindowExA",12,[this](Process& q){
        const U32 ex=arg(q,0),cls_at=arg(q,1),name=arg(q,2),style=arg(q,3);const std::int32_t w=s32(arg(q,6)),h=s32(arg(q,7));const U32 parent=arg(q,8),menu=arg(q,9),inst=arg(q,10),param=arg(q,11);
        const std::string cls=cls_at<0x10000?"#"+std::to_string(cls_at):q.read_string(cls_at,256);
        auto it=classes.find(cls);if(it==classes.end())stop("window class '"+cls+"' (system controls are not modelled)");
        Window win;win.id=next_window;next_window+=16;win.proc=it->second.proc;win.style=style;win.ex_style=ex;win.instance=inst;win.parent=parent;win.menu_id=menu;win.cls=&it->second;
        win.w=w==s32(0x80000000u)?800:std::max(0,w);win.h=h==s32(0x80000000u)?600:std::max(0,h);win.title=name?q.read_string(name,4096):std::string();
        const U32 id=win.id;windows[id]=win;
        // CREATESTRUCTA in scratch guest memory for WM_NCCREATE/WM_CREATE.
        const U32 cs=q.allocate_small(48);const std::array<U32,12> f{param,inst,menu,parent,U32(win.h),U32(win.w),0,0,style,name,cls_at,ex};for(unsigned i=0;i<12;++i)q.memory.store(cs+i*4,f[i],32);
        if(!call(windows.at(id),WM_NCCREATE_,0,cs)){windows.erase(id);return 0u;}
        if(s32(call(windows.at(id),WM_CREATE_,0,cs))==-1){destroy(id);return 0u;}
        if(!window(id))return 0u;
        call(windows.at(id),WM_SIZE_,0,U32(std::uint16_t(win.w))|(U32(std::uint16_t(win.h))<<16));call(windows.at(id),WM_MOVE_,0,0);
        if(style&0x10000000u)show(windows.at(id),true);
        return id;});
    user("DestroyWindow",1,[this](Process& q){if(!window(arg(q,0))){q.set_error(1400);return 0u;}destroy(arg(q,0));return 1u;});
    user("DefWindowProcA",4,[this](Process& q){return default_proc(arg(q,0),arg(q,1),arg(q,2),arg(q,3));});
    user("CallWindowProcA",5,[this](Process& q){const std::array<U32,4> a{arg(q,1),arg(q,2),arg(q,3),arg(q,4)};++callbacks;return q.callback(arg(q,0),a);});
    user("ShowWindow",2,[this](Process& q){auto* w=window(arg(q,0));if(!w)return 0u;const bool was=w->visible;show(*w,arg(q,1)!=0);return U32(was);});
    user("UpdateWindow",1,[](Process&){return 1u;});
    user("CloseWindow",1,[](Process&){return 1u;});
    user("OpenIcon",1,[](Process&){return 1u;});
    user("IsIconic",1,[](Process&){return 0u;});
    user("EnableWindow",2,[](Process&){return 0u;});
    user("SetForegroundWindow",1,[](Process&){return 1u;});
    user("SetFocus",1,[this](Process& q){const U32 old=focus;focus=arg(q,0);return old;});
    user("GetFocus",0,[this](Process&){return focus;});
    user("GetForegroundWindow",0,[this](Process&){return main_window();});
    user("GetActiveWindow",0,[this](Process&){return main_window();});
    user("GetParent",1,[this](Process& q){auto* w=window(arg(q,0));return w?w->parent:0u;});
    user("GetWindow",2,[this](Process& q){auto* w=window(arg(q,0));if(!w)return 0u;return arg(q,1)==4?w->parent:0u;});   // GW_OWNER
    user("GetLastActivePopup",1,[](Process& q){return arg(q,0);});
    user("MoveWindow",6,[this](Process& q){auto* w=window(arg(q,0));if(!w)return 0u;resize(*w,s32(arg(q,3)),s32(arg(q,4)));return 1u;});
    user("SetWindowPos",7,[this](Process& q){auto* w=window(arg(q,0));if(!w)return 0u;const U32 f=arg(q,6);if(!(f&1))resize(*w,s32(arg(q,4)),s32(arg(q,5)));if(f&0x40)show(*w,true);if(f&0x80)show(*w,false);return 1u;});
    auto rect=[](Process& q,U32 at,int l,int t,int r,int b){q.memory.store(at,U32(l),32);q.memory.store(at+4,U32(t),32);q.memory.store(at+8,U32(r),32);q.memory.store(at+12,U32(b),32);};
    user("GetWindowRect",2,[this,rect](Process& q){auto* w=window(arg(q,0));if(!w)return 0u;rect(q,arg(q,1),0,0,w->w,w->h);return 1u;});
    user("GetClientRect",2,[this,rect](Process& q){auto* w=window(arg(q,0));if(!w)return 0u;rect(q,arg(q,1),0,0,w->w,w->h);return 1u;});
    user("AdjustWindowRect",3,[](Process&){return 1u;});
    user("AdjustWindowRectEx",4,[](Process&){return 1u;});
    user("ClientToScreen",2,[](Process&){return 1u;});
    user("ScreenToClient",2,[](Process&){return 1u;});
    user("GetWindowPlacement",2,[this,rect](Process& q){auto* w=window(arg(q,0));if(!w)return 0u;const U32 at=arg(q,1);
        q.memory.store(at,44,32);q.memory.store(at+4,0,32);q.memory.store(at+8,1,32);for(unsigned i=12;i<28;i+=4)q.memory.store(at+i,0xffffffffu,32);rect(q,at+28,0,0,w->w,w->h);return 1u;});
    user("GetWindowLongA",2,[this](Process& q){auto* w=window(arg(q,0));if(!w){q.set_error(1400);return 0u;}const auto i=s32(arg(q,1));
        switch(i){case -4:return w->proc;case -6:return w->instance;case -8:return w->parent;case -12:return w->menu_id;case -16:return w->style|(w->visible?0x10000000u:0);case -20:return w->ex_style;case -21:return w->user;default:return w->extra[i];}});
    user("SetWindowLongA",3,[this](Process& q){auto* w=window(arg(q,0));if(!w){q.set_error(1400);return 0u;}const auto i=s32(arg(q,1));const U32 v=arg(q,2);U32 old=0;
        switch(i){case -4:old=w->proc;w->proc=v;break;case -16:old=w->style;w->style=v;break;case -20:old=w->ex_style;w->ex_style=v;break;case -21:old=w->user;w->user=v;break;case -12:old=w->menu_id;w->menu_id=v;break;default:old=w->extra[i];w->extra[i]=v;}
        return old;});
    user("GetClassLongA",2,[this](Process& q){auto* w=window(arg(q,0));if(!w || !w->cls)return 0u;switch(s32(arg(q,1))){case -12:return w->cls->cursor;case -14:case -34:return w->cls->icon;case -10:return w->cls->brush;case -24:return w->cls->proc;case -26:return w->cls->style;default:return 0u;}});
    user("GetWindowTextA",3,[this](Process& q){auto* w=window(arg(q,0));if(!w || !arg(q,2))return 0u;auto t=w->title;if(t.size()>=arg(q,2))t.resize(arg(q,2)-1);std::vector<std::uint8_t> v(t.begin(),t.end());v.push_back(0);q.memory.copy_in(arg(q,1),v);return U32(t.size());});
    user("SetWindowTextA",2,[this](Process& q){auto* w=window(arg(q,0));if(!w)return 0u;w->title=arg(q,1)?q.read_string(arg(q,1),4096):std::string();return 1u;});
    // ---- messages -------------------------------------------------------------------
    user("PeekMessageA",5,[this](Process& q){Msg m;if(!next_message(m,arg(q,1),arg(q,2),arg(q,3),(arg(q,4)&1)!=0))return 0u;write_msg(arg(q,0),m);return 1u;});
    user("GetMessageA",4,[this](Process& q){Msg m;while(!next_message(m,arg(q,1),arg(q,2),arg(q,3),true)){if(auto* h=platform_host())h->wait(10);}write_msg(arg(q,0),m);return m.message==WM_QUIT_?0u:1u;});
    user("WaitMessage",0,[this](Process&){Msg m;if(!next_message(m,0,0,0,false)){if(auto* h=platform_host())h->wait(10);}return 1u;});
    user("TranslateMessage",1,[this](Process& q){const U32 at=arg(q,0);const U32 m=q.memory.load(at+4,32),vk=q.memory.load(at+8,32);
        if(m==WM_KEYDOWN_){U32 ch=0;if((vk>='0' && vk<='9') || vk==0x20 || vk==0x0D || vk==0x08 || vk==0x1B)ch=vk;else if(vk>='A' && vk<='Z')ch=(keys[0x10]&0x80)?vk:vk+32;if(ch)post(q.memory.load(at,32),WM_CHAR_,ch,q.memory.load(at+12,32));}return 1u;});
    user("DispatchMessageA",1,[this](Process& q){const U32 at=arg(q,0);Msg m{q.memory.load(at,32),q.memory.load(at+4,32),q.memory.load(at+8,32),q.memory.load(at+12,32)};++dispatched;
        if(m.message==WM_TIMER_ && m.lp){const std::array<U32,4> a{m.hwnd,m.message,m.wp,q.memory.load(at+16,32)};return q.callback(m.lp,a);}
        return send(m.hwnd,m.message,m.wp,m.lp);});
    user("SendMessageA",4,[this](Process& q){return send(arg(q,0),arg(q,1),arg(q,2),arg(q,3));});
    user("PostMessageA",4,[this](Process& q){post(arg(q,0),arg(q,1),arg(q,2),arg(q,3));return 1u;});
    user("PostQuitMessage",1,[this](Process& q){post(0,WM_QUIT_,arg(q,0),0);return 0u;});
    user("SetTimer",4,[this](Process& q){const U32 hwnd=arg(q,0);U32 id=arg(q,1);if(!hwnd)id=0x7000+U32(timers.size());
        timers.erase(std::remove_if(timers.begin(),timers.end(),[&](const Timer& t){return t.hwnd==hwnd && t.id==id;}),timers.end());
        const U32 period=std::max<U32>(arg(q,2),10);timers.push_back({hwnd,id,arg(q,3),period,std::chrono::steady_clock::now()+std::chrono::milliseconds(period)});return id?id:1u;});
    user("KillTimer",2,[this](Process& q){const auto n=timers.size();timers.erase(std::remove_if(timers.begin(),timers.end(),[&](const Timer& t){return t.hwnd==arg(q,0) && t.id==arg(q,1);}),timers.end());return timers.size()!=n?1u:0u;});
    // ---- input state ------------------------------------------------------------------
    user("GetCursorPos",1,[this](Process& q){q.memory.store(arg(q,0),U32(cursor_x),32);q.memory.store(arg(q,0)+4,U32(cursor_y),32);return 1u;});
    user("SetCursorPos",2,[this](Process& q){cursor_x=s32(arg(q,0));cursor_y=s32(arg(q,1));return 1u;});
    user("GetKeyboardState",1,[this](Process& q){q.memory.copy_in(arg(q,0),keys);return 1u;});
    user("GetKeyState",1,[this](Process& q){const U32 vk=arg(q,0)&0xff;return U32(std::int16_t((keys[vk]&0x80?0x8000:0)|(keys[vk]&1)));});
    user("GetAsyncKeyState",1,[this](Process& q){const U32 vk=arg(q,0)&0xff;return keys[vk]&0x80?0x8000u:0u;});
    user("SetCapture",1,[this](Process& q){const U32 old=capture;capture=arg(q,0);return old;});
    user("ReleaseCapture",0,[this](Process&){capture=0;return 1u;});
    user("SetCursor",1,[this](Process& q){const U32 old=cursor;cursor=arg(q,0);return old;});
    user("ShowCursor",1,[this](Process& q){cursor_count+=arg(q,0)?1:-1;return U32(cursor_count);});
    user("LoadCursorA",2,[](Process& q){return 0xb1000000u|(arg(q,1)&0xffff);});
    user("LoadIconA",2,[](Process& q){return 0xb1100000u|(arg(q,1)&0xffff);});
    user("WINNLSEnableIME",2,[](Process&){return 1u;});
    user("MessageBoxA",4,[](Process& q){
        const auto t=arg(q,1)?q.read_string(arg(q,1),4096):std::string(),c=arg(q,2)?q.read_string(arg(q,2),512):std::string();
        std::fprintf(stderr,"[MessageBoxA] [%s] %s\n",text::cp932_to_utf8(c).c_str(),text::cp932_to_utf8(t).c_str());const U32 k=arg(q,3)&0xf;return k==3 || k==4?6u:1u;});
    user("GetSystemMetrics",1,[this](Process& q){switch(arg(q,0)){case 0:case 16:case 78:return U32(screen_w);case 1:case 17:case 79:return U32(screen_h);case 11:case 12:return 32u;case 13:case 14:return 32u;case 49:case 50:return 16u;case 80:return 1u;default:return 0u;}});
    user("SystemParametersInfoA",4,[this,rect](Process& q){if(arg(q,0)==0x30){rect(q,arg(q,2),0,0,screen_w,screen_h);return 1u;}if(arg(q,2) && arg(q,0)<0x1000 && (arg(q,0)&1)==0)q.memory.store(arg(q,2),0,32);return 1u;});
    // ---- rectangles -------------------------------------------------------------------
    auto load_rect=[](Process& q,U32 at){return std::array<std::int32_t,4>{s32(q.memory.load(at,32)),s32(q.memory.load(at+4,32)),s32(q.memory.load(at+8,32)),s32(q.memory.load(at+12,32))};};
    user("IsRectEmpty",1,[load_rect](Process& q){auto r=load_rect(q,arg(q,0));return r[2]<=r[0] || r[3]<=r[1]?1u:0u;});
    user("OffsetRect",3,[load_rect,rect](Process& q){auto r=load_rect(q,arg(q,0));const auto dx=s32(arg(q,1)),dy=s32(arg(q,2));rect(q,arg(q,0),r[0]+dx,r[1]+dy,r[2]+dx,r[3]+dy);return 1u;});
    user("UnionRect",3,[load_rect,rect](Process& q){auto a=load_rect(q,arg(q,1)),b=load_rect(q,arg(q,2));const bool ea=a[2]<=a[0] || a[3]<=a[1],eb=b[2]<=b[0] || b[3]<=b[1];
        if(ea && eb){rect(q,arg(q,0),0,0,0,0);return 0u;}if(ea)a=b;else if(!eb){a={std::min(a[0],b[0]),std::min(a[1],b[1]),std::max(a[2],b[2]),std::max(a[3],b[3])};}rect(q,arg(q,0),a[0],a[1],a[2],a[3]);return 1u;});
    user("SetRect",5,[rect](Process& q){rect(q,arg(q,0),s32(arg(q,1)),s32(arg(q,2)),s32(arg(q,3)),s32(arg(q,4)));return 1u;});
    user("IntersectRect",3,[load_rect,rect](Process& q){auto a=load_rect(q,arg(q,1)),b=load_rect(q,arg(q,2));std::array<std::int32_t,4> r{std::max(a[0],b[0]),std::max(a[1],b[1]),std::min(a[2],b[2]),std::min(a[3],b[3])};
        if(r[2]<=r[0] || r[3]<=r[1]){rect(q,arg(q,0),0,0,0,0);return 0u;}rect(q,arg(q,0),r[0],r[1],r[2],r[3]);return 1u;});
    user("PtInRect",3,[load_rect](Process& q){auto r=load_rect(q,arg(q,0));const auto x=s32(arg(q,1)),y=s32(arg(q,2));return x>=r[0] && x<r[2] && y>=r[1] && y<r[3]?1u:0u;});
    // ---- menus ------------------------------------------------------------------------
    user("LoadMenuA",2,[this](Process& q){
        ResourceName rn;if(arg(q,1)<0x10000)rn=std::uint16_t(arg(q,1));else{std::u16string s;for(char c:q.read_string(arg(q,1),256))s.push_back(char16_t(std::toupper(static_cast<unsigned char>(c))));rn=s;}
        auto res=find_resource(q.source_image(),std::uint16_t(4),rn,0x411);if(!res)res=find_resource(q.source_image(),std::uint16_t(4),rn);if(!res){q.set_error(1814);return 0u;}
        auto b=resource_bytes(q.source_image(),*res);if(b.size()<4)return 0u;std::size_t at=4u+(b[2]|(b[3]<<8));bool end=false;return parse_menu(b,at,end);});
    user("DestroyMenu",1,[this](Process& q){return menus.erase(arg(q,0))?1u:0u;});
    user("GetSubMenu",2,[this](Process& q){auto* i=menu_item(arg(q,0),arg(q,1),true);return i?i->sub:0u;});
    user("CheckMenuItem",3,[this](Process& q){auto* i=menu_item(arg(q,0),arg(q,1),(arg(q,2)&0x400)!=0);if(!i)return 0xffffffffu;const U32 was=i->flags&8;i->flags=(i->flags&~8u)|(arg(q,2)&8);return was;});
    user("EnableMenuItem",3,[this](Process& q){auto* i=menu_item(arg(q,0),arg(q,1),(arg(q,2)&0x400)!=0);if(!i)return 0xffffffffu;const U32 was=i->flags&3;i->flags=(i->flags&~3u)|(arg(q,2)&3);return was;});
    user("DeleteMenu",3,[this](Process& q){auto it=menus.find(arg(q,0));if(it==menus.end())return 0u;auto& v=it->second.items;
        if(arg(q,2)&0x400){if(arg(q,1)>=v.size())return 0u;v.erase(v.begin()+arg(q,1));return 1u;}
        for(auto i=v.begin();i!=v.end();++i)if(!i->sub && i->id==arg(q,1)){v.erase(i);return 1u;}return 0u;});
    user("GetMenuItemInfoA",4,[this](Process& q){auto* i=menu_item(arg(q,0),arg(q,1),arg(q,2)!=0);if(!i)return 0u;const U32 at=arg(q,3),mask=q.memory.load(at+4,32);
        if(mask&0x110)q.memory.store(at+8,i->flags&0x6b00,32);if(mask&1)q.memory.store(at+12,i->flags&0x8b,32);if(mask&2)q.memory.store(at+16,i->id,32);if(mask&4)q.memory.store(at+20,i->sub,32);
        if(mask&0x50){const auto s=text::u16_to_cp932(i->text);const U32 out=q.memory.load(at+36,32),cap=q.memory.load(at+40,32);
            if(out && cap){auto t=s;if(t.size()>=cap)t.resize(cap-1);std::vector<std::uint8_t> v(t.begin(),t.end());v.push_back(0);q.memory.copy_in(out,v);}q.memory.store(at+40,U32(s.size()),32);}
        return 1u;});
    user("SetMenuItemInfoA",4,[this](Process& q){auto* i=menu_item(arg(q,0),arg(q,1),arg(q,2)!=0);if(!i)return 0u;const U32 at=arg(q,3),mask=q.memory.load(at+4,32);
        if(mask&1)i->flags=(i->flags&~0x8bu)|(q.memory.load(at+12,32)&0x8b);if(mask&2)i->id=q.memory.load(at+16,32);
        if(mask&0x50){const U32 s=q.memory.load(at+36,32);i->text=s?text::cp932_to_u16(q.read_string(s,1024)):std::u16string();}return 1u;});
    // TPM_RETURNCMD (0x100) returns the id; otherwise the choice is posted as WM_COMMAND.
    for(bool ex:{true,false})user(ex?"TrackPopupMenuEx":"TrackPopupMenu",ex?6:7,[this,ex](Process& q){
        const U32 flags=arg(q,1),hwnd=arg(q,ex?4:5);U32 id=0;
        if(pending_menu_command && std::chrono::steady_clock::now()<pending_menu_until){auto* it=menu_item(arg(q,0),pending_menu_command,false);if(it && !(it->flags&3))id=pending_menu_command;pending_menu_command=0;}
        else{pending_menu_command=0;id=popup_menu(arg(q,0),s32(arg(q,2)),s32(arg(q,3)));}
        if(std::getenv("WINRECOMP_TRACE_INPUT"))std::fprintf(stderr,"[menu] TrackPopupMenu flags=%x at %d,%d -> %u\n",flags,s32(arg(q,2)),s32(arg(q,3)),id);
        if(flags&0x100)return id;if(id)post(hwnd,0x111,id&0xffff,0);return id?1u:0u;});
    user("LoadAcceleratorsA",2,[](Process&){return 0u;});
    user("TranslateAcceleratorA",3,[](Process&){return 0u;});
    // ---- GDI ---------------------------------------------------------------------------
    user("GetDC",1,[this](Process& q){const U32 t=gdi_token();Dc d;d.window=arg(q,0);dcs[t]=d;return t;});
    user("ReleaseDC",2,[this](Process& q){auto it=dcs.find(arg(q,1));if(it==dcs.end() || it->second.surface)return 0u;dcs.erase(it);return 1u;});
    gdi("CreateCompatibleDC",1,[this](Process&){const U32 t=gdi_token();dcs[t]=Dc{};return t;});
    gdi("DeleteDC",1,[this](Process& q){return dcs.erase(arg(q,0))?1u:0u;});
    gdi("GetDeviceCaps",2,[this](Process& q){switch(arg(q,1)){case 8:return U32(screen_w);case 10:return U32(screen_h);case 12:return 32u;case 14:return 1u;case 24:return 0xffffffffu;case 38:return 0x7e99u;case 88:case 90:return 96u;case 116:return 60u;default:return 0u;}});
    gdi("GetStockObject",1,[this](Process& q){return stock_object(arg(q,0));});
    gdi("CreateFontA",14,[this](Process& q){Font f;f.height=s32(arg(q,0));f.weight=s32(arg(q,4));f.italic=arg(q,5);f.charset=arg(q,8);f.pitch=arg(q,12);f.face=arg(q,13)?q.read_string(arg(q,13),64):std::string();
        if(text_code_page(q.options)==936){f.face="SimHei";f.charset=134;}   // GBK translation: SimHei, GB2312
        if(std::getenv("WINRECOMP_TRACE_GDI"))std::fprintf(stderr,"[gdi] CreateFontA face='%s' height=%d\n",text::cp932_to_utf8(f.face).c_str(),f.height);
        const U32 t=gdi_token();fonts[t]=f;return t;});
    gdi("CreatePen",3,[this](Process& q){Pen pen;pen.width=std::max(1,s32(arg(q,1)));pen.color=arg(q,2)&0xffffff;const U32 t=gdi_token();pens[t]=pen;return t;});
    gdi("DeleteObject",1,[this](Process& q){const U32 t=arg(q,0);if(is_stock(t))return 1u;if(fonts.erase(t)){for(auto it=glyphs.begin();it!=glyphs.end();)if(std::get<0>(it->first)==t)it=glyphs.erase(it);else ++it;return 1u;}return (pens.erase(t)||brushes.erase(t))?1u:0u;});
    gdi("SelectObject",2,[this](Process& q){auto& d=dc(arg(q,0));const U32 t=arg(q,1);U32 old=0;
        if(fonts.contains(t)){old=d.font?d.font:stock_object(13);d.font=t;}else if(pens.contains(t)){old=d.pen?d.pen:stock_object(7);d.pen=t;}else if(brushes.contains(t)){old=d.brush?d.brush:stock_object(0);d.brush=t;}
        return old;});
    gdi("SetBkMode",2,[this](Process& q){auto& d=dc(arg(q,0));const int old=d.bkmode;d.bkmode=s32(arg(q,1));return U32(old);});
    gdi("SetTextColor",2,[this](Process& q){auto& d=dc(arg(q,0));const U32 old=d.text_color;d.text_color=arg(q,1)&0xffffff;return old;});
    gdi("SetBkColor",2,[this](Process& q){auto& d=dc(arg(q,0));const U32 old=d.bk_color;d.bk_color=arg(q,1)&0xffffff;return old;});
    gdi("MoveToEx",4,[this](Process& q){auto& d=dc(arg(q,0));if(arg(q,3)){q.memory.store(arg(q,3),U32(d.cx),32);q.memory.store(arg(q,3)+4,U32(d.cy),32);}d.cx=s32(arg(q,1));d.cy=s32(arg(q,2));return 1u;});
    gdi("LineTo",3,[this](Process& q){auto& d=dc(arg(q,0));const int x1=s32(arg(q,1)),y1=s32(arg(q,2));U32 color=0;if(d.pen && pens.contains(d.pen))color=pens.at(d.pen).color;
        int x=d.cx,y=d.cy;const int dx=std::abs(x1-x),dy=-std::abs(y1-y),sx=x<x1?1:-1,sy=y<y1?1:-1;int err=dx+dy;
        while(x!=x1 || y!=y1){put_pixel(d,x,y,color,255);const int e2=2*err;if(e2>=dy){err+=dy;x+=sx;}if(e2<=dx){err+=dx;y+=sy;}}   // GDI excludes the end point
        d.cx=x1;d.cy=y1;return 1u;});
    gdi("TextOutA",5,[this](Process& q){const U32 hdc=arg(q,0);auto s=q.read_string(arg(q,3),std::max<U32>(arg(q,4),1));s.resize(std::min<std::size_t>(s.size(),arg(q,4)));
        int x=s32(arg(q,1));const int y=s32(arg(q,2));auto ff=face_for(dc_font(hdc));
        for(std::size_t i=0;i<s.size();++i){U32 code=std::uint8_t(s[i]);if(text::lead_byte(text_code_page(q.options),std::uint8_t(code)) && i+1<s.size()){code=(code<<8)|std::uint8_t(s[++i]);}
            const Glyph& g=glyph(hdc,code,false);auto& d=dc(hdc);
            if(d.bkmode==2)for(int yy=0;yy<ff->ascent+ff->descent;++yy)for(int xx=0;xx<g.adv;++xx)put_pixel(d,x+xx,y+yy,d.bk_color,255);
            for(int yy=0;yy<g.bh;++yy)for(int xx=0;xx<g.bw;++xx)put_pixel(d,x+g.ox+xx,y+ff->ascent-g.oy+yy,d.text_color,g.gray[std::size_t(yy)*g.bw+xx]);
            x+=g.adv;}
        return 1u;});
    gdi("BitBlt",9,[this](Process& q){auto& d=dc(arg(q,0));const int x=s32(arg(q,1)),y=s32(arg(q,2)),w=s32(arg(q,3)),h=s32(arg(q,4));const U32 rop=arg(q,8);
        if(rop==0x42 || rop==0xff0062){for(int yy=0;yy<h;++yy)for(int xx=0;xx<w;++xx)put_pixel(d,x+xx,y+yy,rop==0x42?0:0xffffff,255);return 1u;}
        auto it=dcs.find(arg(q,5));if(it==dcs.end() || !it->second.pixels || !d.pixels)return 1u;auto& s=it->second;const int sx=s32(arg(q,6)),sy=s32(arg(q,7));
        for(int yy=0;yy<h;++yy)for(int xx=0;xx<w;++xx){const int px=sx+xx,py=sy+yy;if(px<0 || py<0 || U32(px)>=s.w || U32(py)>=s.h)continue;const U32 v=q.memory.load(s.pixels+U32(py)*s.pitch+U32(px)*4,32);
            put_pixel(d,x+xx,y+yy,((v&0xff)<<16)|(v&0xff00)|((v>>16)&0xff),255);}
        return 1u;});
    gdi("GetTextFaceA",3,[this](Process& q){auto& f=dc_font(arg(q,0));auto s=f.face;const U32 count=arg(q,1),out=arg(q,2);if(!out || !count)return U32(s.size()+1);if(s.size()>=count)s.resize(count-1);std::vector<std::uint8_t> v(s.begin(),s.end());v.push_back(0);q.memory.copy_in(out,v);return U32(s.size());});
    gdi("GetTextMetricsA",2,[this](Process& q){const U32 hdc=arg(q,0);Font& f=dc_font(hdc);auto ff=face_for(f);std::vector<std::uint8_t> tm(56,0);
        auto put=[&](unsigned at,std::int32_t v){std::memcpy(tm.data()+at,&v,4);};
        put(0,ff->ascent+ff->descent);put(4,ff->ascent);put(8,ff->descent);put(12,ff->internal);put(16,0);put(20,ff->ave);put(24,ff->maxw);put(28,f.weight?f.weight:400);put(32,0);put(36,96);put(40,96);
        tm[44]=0x20;tm[45]=0xFC;tm[46]=0x1F;tm[47]=0x20;tm[48]=f.italic?1:0;tm[52]=std::uint8_t(0x30|0x06|(ff->proportional?1:0));tm[53]=128;
        q.memory.copy_in(arg(q,1),tm);return 1u;});
    gdi("GetCharABCWidthsA",4,[this](Process& q){const U32 hdc=arg(q,0),first=arg(q,1),last=arg(q,2);if(last<first || last-first>255)return 0u;
        for(U32 c=first;c<=last;++c){const Glyph& g=glyph(hdc,c,false);const std::int32_t a=g.bw?g.ox:0,b=std::max(1,g.bw),cc=g.adv-a-b;const U32 at=arg(q,3)+(c-first)*12;
            q.memory.store(at,U32(a),32);q.memory.store(at+4,U32(b),32);q.memory.store(at+8,U32(cc),32);}
        return 1u;});
    gdi("GetGlyphOutlineA",7,[this](Process& q){
        const U32 hdc=arg(q,0),code=arg(q,1),format=arg(q,2),gm=arg(q,3),size=arg(q,4),out=arg(q,5);const U32 base=format&0x7f;const bool index=(format&0x80)!=0;
        // MAT2: only scaling (diagonal) transforms are modelled.
        float mx=1,my=1;if(const U32 m=arg(q,6)){auto fixed=[&](U32 at){const U32 v=q.memory.load(at,32);return float(std::int16_t(v>>16))+float(v&0xffff)/65536.f;};mx=fixed(m);my=fixed(m+12);if(fixed(m+4)!=0 || fixed(m+8)!=0)stop("rotating/shearing MAT2");if(mx<=0 || my<=0){mx=my=1;}}
        const Glyph& g=glyph(hdc,code,index,mx,my);
        {static int traced=0;if(std::getenv("WINRECOMP_TRACE_GDI") && traced<40){++traced;const U32 m=arg(q,6);auto& f=dc_font(hdc);std::fprintf(stderr,"[gdi] GGO code=%04x fmt=%u font=%d mat=%08x %08x %08x %08x box=%dx%d adv=%d\n",code,format,f.height,m?q.memory.load(m,32):0,m?q.memory.load(m+4,32):0,m?q.memory.load(m+8,32):0,m?q.memory.load(m+12,32):0,g.bw,g.bh,g.adv);}}
        const int bw=std::max(1,g.bw),bh=std::max(1,g.bh);
        if(gm){q.memory.store(gm,U32(bw),32);q.memory.store(gm+4,U32(bh),32);q.memory.store(gm+8,U32(g.bw?g.ox:0),32);q.memory.store(gm+12,U32(g.bh?g.oy:0),32);q.memory.store(gm+16,U32(std::uint16_t(g.adv)),16);q.memory.store(gm+18,0,16);}
        if(base==0)return 1u;
        if(base!=1 && base!=4 && base!=5 && base!=6)stop("GetGlyphOutlineA format "+std::to_string(format));
        if(!g.bw || !g.bh)return 0u;
        const U32 pitch=base==1?((U32(g.bw)+31)/32)*4:((U32(g.bw)+3)&~3u);const U32 need=pitch*U32(g.bh);
        if(!out || !size)return need;if(size<need)return 0xffffffffu;
        const int levels=base==4?4:base==5?16:64;std::vector<std::uint8_t> v(need,0);
        for(int y=0;y<g.bh;++y)for(int x=0;x<g.bw;++x){const int s=g.gray[std::size_t(y)*g.bw+x];
            if(base==1){if(s>=128)v[std::size_t(y)*pitch+x/8]|=std::uint8_t(0x80>>(x%8));}
            else v[std::size_t(y)*pitch+x]=std::uint8_t((s*levels+127)/255);}
        q.memory.copy_in(out,v);return need;});
    gdi("AddFontResourceA",1,[this](Process& q){try{const auto path=guest_file_path(q,q.read_string(arg(q,0),1024)).string();if(!load_file(path))return 0u;private_fonts.push_back(path);return 1u;}catch(const GuestFault&){return 0u;}});
    gdi("RemoveFontResourceA",1,[](Process&){return 1u;});
}
}
std::unique_ptr<GuiBackend> install_portable_gui(Process& process){
#ifdef _WIN32
    if(!platform_host())set_platform_host(make_win32_platform_host(process));
#endif
    return std::make_unique<PortableGui>(process);
}
}
