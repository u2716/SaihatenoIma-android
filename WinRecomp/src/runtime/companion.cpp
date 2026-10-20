// Guest hooks and the companion-display data feed. A hooked instruction calls
// wr::guest_hook before it executes; the --text-hook observer reads the page
// of text the game is about to add to its history: at the hooked function's
// entry [esp+4] is the row count and the buffer holds that many
// [u32 length][CP932 bytes] records.
#include "winrecomp/companion.hpp"
#include "winrecomp/text.hpp"
#include "winrecomp/win32_state.hpp"
#include <cstdio>
#include <fstream>
#include <cstdlib>
#include <deque>
#include <functional>
#include <span>
#include <map>
#include <mutex>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif
namespace wr {
namespace {
struct Feed {
    std::mutex lock;std::deque<CompanionLine> lines;std::uint64_t serial{};std::deque<int> actions;int tab_requests{};
    std::map<U32,std::function<bool(Cpu&,Memory&)>> hooks;
};
Feed& feed(){static auto* f=new Feed;return *f;}
std::string decode(const std::string& cp932,unsigned cp=932){
    if(cp!=932)return text::to_utf8(cp,cp932);
#ifdef _WIN32
    const int n=MultiByteToWideChar(932,0,cp932.data(),int(cp932.size()),nullptr,0);std::u16string w(std::size_t(n>0?n:0),u'\0');
    if(n>0)MultiByteToWideChar(932,0,cp932.data(),int(cp932.size()),reinterpret_cast<wchar_t*>(w.data()),n);return text::u16_to_utf8(w);
#else
    return text::cp932_to_utf8(cp932);
#endif
}
// Current offset of a guest file handle's host file (file I/O goes straight to the OS handle).
std::int64_t host_position(const Win32State::File& f){
#ifdef _WIN32
    LARGE_INTEGER zero{},at{};if(!SetFilePointerEx(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(f.stream))),zero,&at,FILE_CURRENT))return -1;return at.QuadPart;
#else
    return ::lseek(fileno(f.stream),0,SEEK_CUR);
#endif
}
// --png-overlay: a translation's replacement images. The hooked routine is the archive's PNG read
// callback, cdecl (buffer, length, _, stream) returning 0, where stream+4 is the file handle, +0x74 the
// entry's start offset and +0x7c/+0x80 the XOR key (pointer, length; the key cycles over length-1 bytes).
// When it is asked for a PNG signature, the whole decrypted image is hashed (djb2); an overlay file
// name_<hash>.png then serves this and the following reads of that handle until it is used up or the
// game moves the file pointer.
void install_png_overlay(Process& p){
    struct Mapping{std::int64_t position;std::vector<std::uint8_t> data;std::size_t at{};};
    auto images=std::make_shared<std::map<U32,std::filesystem::path>>();auto active=std::make_shared<std::map<U32,Mapping>>();
    std::error_code ec;
    for(const auto& e:std::filesystem::directory_iterator(p.options.data_root/p.options.png_overlay_dir,ec)){
        const auto stem=e.path().stem().string();const auto bar=stem.rfind('_');if(e.path().extension()!=".png" || bar==std::string::npos)continue;
        try{(*images)[U32(std::stoul(stem.substr(bar+1),nullptr,16))]=e.path();}catch(const std::exception&){}
    }
    static const bool trace=std::getenv("WINRECOMP_TRACE_PNG")!=nullptr;
    if(trace)std::fprintf(stderr,"[png] %zu overlay images\n",images->size());
    if(images->empty())return;
    feed().hooks[p.options.png_overlay_pc]=[&p,images,active](Cpu& s,Memory& m){
        const U32 buffer=m.load(s.r[ESP]+4,32),length=m.load(s.r[ESP]+8,32),stream=m.load(s.r[ESP]+16,32),handle=m.load(stream+4,32);
        auto file=p.state().files.find(handle);if(file==p.state().files.end())return false;
        const auto position=host_position(file->second);
        auto serve=[&](Mapping& map){
            const std::size_t n=std::min<std::size_t>(length,map.data.size()-map.at);m.copy_in(buffer,std::span(map.data.data()+map.at,n));map.at+=n;
            if(map.at>=map.data.size())active->erase(handle);
            s.r[EAX]=0;s.eip=m.load(s.r[ESP],32);s.r[ESP]+=4;return true;};
        if(auto it=active->find(handle);it!=active->end()){if(it->second.position==position)return serve(it->second);active->erase(it);}
        if(length!=8 || position<0)return false;
        const U32 key_at=m.load(stream+0x7c,32),key_length=m.load(stream+0x80,32);if(!key_at || key_length<2 || key_length>4096)return false;
        std::vector<std::uint8_t> key(key_length);m.copy_out(key_at,key);
        std::ifstream in(file->second.path,std::ios::binary);if(!in)return false;in.seekg(position);
        std::uint64_t offset=std::uint64_t(position-std::int64_t(m.load(stream+0x74,32)));std::vector<std::uint8_t> png;
        auto take=[&](std::size_t n){const auto old=png.size();if(old+n>64u*1024*1024)return false;png.resize(old+n);
            if(!in.read(reinterpret_cast<char*>(png.data()+old),std::streamsize(n)))return false;
            for(std::size_t i=old;i<png.size();++i)png[i]^=key[(offset+i)%(key_length-1)];return true;};
        static const std::uint8_t signature[8]={0x89,'P','N','G',0x0d,0x0a,0x1a,0x0a};
        if(!take(8) || !std::equal(png.begin(),png.end(),signature))return false;
        for(;;){
            if(!take(8))return false;const std::uint8_t* c=png.data()+png.size()-8;
            const U32 size=U32(c[0])<<24|U32(c[1])<<16|U32(c[2])<<8|c[3];const bool end=std::equal(c+4,c+8,"IEND");
            if(!take(std::size_t(size)+4))return false;if(end)break;
        }
        U32 hash=5381;for(auto b:png)hash=hash*33+b;
        auto image=images->find(hash);if(trace)std::fprintf(stderr,"[png] %08x %zu bytes%s\n",hash,png.size(),image==images->end()?"":" -> overlay");
        if(image==images->end())return false;
        std::ifstream replacement(image->second,std::ios::binary);std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(replacement)),std::istreambuf_iterator<char>());
        if(data.size()<8)return false;
        return serve((*active)[handle]=Mapping{position,std::move(data)});
    };
}
}
bool guest_hook(Cpu& s,Memory& m,U32 pc){
    auto& f=feed();auto it=f.hooks.find(pc);return it!=f.hooks.end() && it->second(s,m);
}
void install_companion(Process& p){
    if(p.options.png_overlay_pc)install_png_overlay(p);
    // --crc-bypass: the checksum routine (args in registers, plain ret) yields 0 and stores 0 to [esi],
    // as a translation loader does so that its modified data passes integrity checks.
    for(U32 pc:p.options.crc_bypass)feed().hooks[pc]=[](Cpu& s,Memory& m){
        if(s.r[ESI])m.store(s.r[ESI],0,16);s.r[EAX]=0;s.eip=m.load(s.r[ESP],32);s.r[ESP]+=4;return true;};
    if(!p.options.text_hook_pc)return;
    const U32 buffer=p.options.text_hook_buffer;const unsigned text_cp=text_code_page(p.options);
    feed().hooks[p.options.text_hook_pc]=[buffer,text_cp](Cpu& s,Memory& m){
        try{
            const U32 rows=m.load(s.r[ESP]+4,32);if(!rows || rows>64)return false;
            std::string page;U32 at=buffer;
            for(U32 r=0;r<rows;++r){
                const U32 len=m.load(at,32);if(len>4096)return false;
                std::string row(len,'\0');m.copy_out(at+4,std::span(reinterpret_cast<std::uint8_t*>(row.data()),len));
                if(const auto z=row.find('\0');z!=std::string::npos)row.resize(z);
                if(!page.empty())page.push_back('\n');page+=decode(row,text_cp);at+=4+len;
            }
            if(page.empty())return false;
            static const bool trace=std::getenv("WINRECOMP_TRACE_TEXT")!=nullptr;
            if(trace)std::fprintf(stderr,"[text] %s\n",page.c_str());
            auto& f=feed();std::lock_guard g(f.lock);
            f.lines.push_back({++f.serial,page});if(f.lines.size()>2000)f.lines.pop_front();
        }catch(const GuestFault&){}
        return false;
    };
}
std::vector<CompanionLine> companion_lines_after(std::uint64_t serial,std::size_t limit){
    auto& f=feed();std::lock_guard g(f.lock);std::vector<CompanionLine> out;
    for(const auto& l:f.lines)if(l.serial>serial)out.push_back(l);
    if(out.size()>limit)out.erase(out.begin(),out.end()-std::ptrdiff_t(limit));
    return out;
}
void companion_post(int action){auto& f=feed();std::lock_guard g(f.lock);f.actions.push_back(action);}
bool companion_take(int& action){auto& f=feed();std::lock_guard g(f.lock);if(f.actions.empty())return false;action=f.actions.front();f.actions.pop_front();return true;}
void companion_request_next_tab(){auto& f=feed();std::lock_guard g(f.lock);++f.tab_requests;}
int companion_take_tab_requests(){auto& f=feed();std::lock_guard g(f.lock);const int n=f.tab_requests;f.tab_requests=0;return n;}
}
