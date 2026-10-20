// Guest-side Visual C++ 2008 runtime (MSVCR90/MSVCP90) and the KERNEL32
// functions it depends on. Everything operates on guest memory: no host
// pointer, FILE* or allocation ever becomes a guest value.
#include "winrecomp/process.hpp"
#include "winrecomp/win32_state.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <thread>
#include <bit>
namespace wr {
struct CrtState {
    // Guest heap: one large reservation, committed on demand. Small blocks are
    // recycled by exact 16-byte size class; large blocks by best fit.
    static constexpr U32 heap_base=0x20000000u, heap_size=0x1f000000u;
    U32 top{heap_base},committed{heap_base};
    std::map<U32,U32> blocks;                       // address -> rounded size
    std::map<U32,std::vector<U32>> small_free;      // size -> addresses
    std::multimap<U32,U32> large_free;              // size -> address
    std::map<U32,std::FILE*> files;                 // guest FILE token -> host stream
    U32 iob{},fmode{},commode{},adjust_fdiv{},acmdln{},acmdln_value{},exception_vtable{};
    std::vector<U32> onexit;
    U32 rand_state{1};
    struct Event { bool manual{},signaled{}; };
    std::map<U32,Event> events;
    U32 next_event{0xc8000000u};
};
namespace {
U32 arg(Process& p,unsigned n){return p.argument(n);}
CrtState& crt(Process& p){return *p.state().crt;}
[[noreturn]] void unsupported(Process& p,const std::string& why){throw GuestFault(FaultKind::unsupported,p.cpu.eip,why);}

// ---- guest memory helpers ----------------------------------------------
std::vector<std::uint8_t> read_bytes(Process& p,U32 at,std::size_t n){std::vector<std::uint8_t> v(n);if(n)p.memory.copy_out(at,v);return v;}
void write_bytes(Process& p,U32 at,std::span<const std::uint8_t> v){if(!v.empty())p.memory.copy_in(at,v);}
void write_cstr(Process& p,U32 at,const std::string& s){std::vector<std::uint8_t> v(s.begin(),s.end());v.push_back(0);write_bytes(p,at,v);}
void guest_memmove(Process& p,U32 dest,U32 src,U32 n){if(!n)return;auto v=read_bytes(p,src,n);write_bytes(p,dest,v);}
void guest_memset(Process& p,U32 dest,std::uint8_t c,U32 n){if(!n)return;std::vector<std::uint8_t> v(n,c);write_bytes(p,dest,v);}

// ---- heap ---------------------------------------------------------------
U32 round16(U32 n){return (std::max<U32>(n,1)+15u)&~15u;}
U32 guest_malloc(Process& p,U32 size) {
    auto& c=crt(p);if(size>0x10000000u)return 0;const U32 r=round16(size);
    if(r<=4096) {
        auto it=c.small_free.find(r);
        if(it!=c.small_free.end() && !it->second.empty()){const U32 a=it->second.back();it->second.pop_back();c.blocks[a]=r;return a;}
    } else {
        auto it=c.large_free.lower_bound(r);
        if(it!=c.large_free.end() && it->first<=r*2){const U32 a=it->second,s=it->first;c.large_free.erase(it);c.blocks[a]=s;return a;}
    }
    if(std::uint64_t(c.top)+r>std::uint64_t(CrtState::heap_base)+CrtState::heap_size)return 0;
    const U32 a=c.top;c.top+=r;
    if(c.top>c.committed){const U32 end=(c.top+0xffffu)&~0xffffu;p.memory.commit(c.committed,end-c.committed,Memory::Read|Memory::Write);c.committed=end;}
    c.blocks[a]=r;return a;
}
void guest_free(Process& p,U32 a) {
    if(!a)return;auto& c=crt(p);auto it=c.blocks.find(a);
    if(it==c.blocks.end())unsupported(p,"free() of a pointer the guest heap did not allocate: "+hex(a));
    const U32 r=it->second;c.blocks.erase(it);
    if(r<=4096)c.small_free[r].push_back(a);else c.large_free.emplace(r,a);
}
U32 guest_strdup(Process& p,const std::string& s){const U32 a=guest_malloc(p,U32(s.size()+1));if(!a)unsupported(p,"guest heap exhausted");write_cstr(p,a,s);return a;}

// ---- code page 932 (Shift-JIS) ------------------------------------------
// DBCS lead bytes of the game-text code page (932, or 936 for GBK translations).
bool sjis_lead(Process& p,unsigned b) {
    const auto cp=text_code_page(p.options);
    if(cp==936)return b>=0x81 && b<=0xfe;
    if(cp!=932)return false;
    return (b>=0x81 && b<=0x9f) || (b>=0xe0 && b<=0xfc);
}
// Byte offsets of character starts within s.
std::vector<std::size_t> mb_starts(Process& p,const std::string& s) {
    std::vector<std::size_t> v;for(std::size_t n=0;n<s.size();){v.push_back(n);n+=(sjis_lead(p,std::uint8_t(s[n])) && n+1<s.size())?2:1;}return v;
}
U32 mb_char_at(Process& p,const std::string& s,std::size_t n){const unsigned b=std::uint8_t(s[n]);if(sjis_lead(p,b) && n+1<s.size())return (b<<8)|std::uint8_t(s[n+1]);return b;}

// ---- printf -------------------------------------------------------------
// MSVC printf over a guest va_list. Each conversion is rendered by the host
// snprintf with an equivalent, explicitly-sized specifier.
std::string format(Process& p,const std::string& fmt,U32 args) {
    std::string out;std::size_t i=0;
    auto next32=[&]{const U32 v=p.memory.load(args,32);args+=4;return v;};
    auto next64=[&]{const std::uint64_t lo=next32();const std::uint64_t hi=next32();return lo|(hi<<32);};
    while(i<fmt.size()) {
        if(fmt[i]!='%'){out+=fmt[i++];continue;}
        if(i+1<fmt.size() && fmt[i+1]=='%'){out+='%';i+=2;continue;}
        std::string spec="%";++i;
        while(i<fmt.size() && std::strchr("-+ #0",fmt[i]))spec+=fmt[i++];
        if(i<fmt.size() && fmt[i]=='*'){spec+=std::to_string(std::bit_cast<std::int32_t>(next32()));++i;}else while(i<fmt.size() && std::isdigit(std::uint8_t(fmt[i])))spec+=fmt[i++];
        if(i<fmt.size() && fmt[i]=='.') {
            spec+=fmt[i++];
            if(i<fmt.size() && fmt[i]=='*'){spec+=std::to_string(std::bit_cast<std::int32_t>(next32()));++i;}else while(i<fmt.size() && std::isdigit(std::uint8_t(fmt[i])))spec+=fmt[i++];
        }
        bool wide64=false;
        if(fmt.compare(i,3,"I64")==0){wide64=true;i+=3;}
        else if(fmt.compare(i,3,"I32")==0)i+=3;
        else if(fmt.compare(i,2,"ll")==0){wide64=true;i+=2;}
        else while(i<fmt.size() && std::strchr("hlLwI",fmt[i]))++i;
        if(i>=fmt.size())break;
        const char conv=fmt[i++];char buffer[512];int n=0;
        switch(conv) {
        case 'd':case 'i':
            if(wide64)n=std::snprintf(buffer,sizeof buffer,(spec+"lld").c_str(),static_cast<long long>(std::bit_cast<std::int64_t>(next64())));
            else n=std::snprintf(buffer,sizeof buffer,(spec+"d").c_str(),std::bit_cast<std::int32_t>(next32()));break;
        case 'u':case 'x':case 'X':case 'o':
            if(wide64)n=std::snprintf(buffer,sizeof buffer,(spec+"ll"+conv).c_str(),static_cast<unsigned long long>(next64()));
            else n=std::snprintf(buffer,sizeof buffer,(spec+conv).c_str(),unsigned(next32()));break;
        case 'p':n=std::snprintf(buffer,sizeof buffer,"%08X",unsigned(next32()));break;
        case 'c':n=std::snprintf(buffer,sizeof buffer,(spec+"c").c_str(),int(next32()&0xff));break;
        case 'e':case 'E':case 'f':case 'g':case 'G':
            n=std::snprintf(buffer,sizeof buffer,(spec+conv).c_str(),std::bit_cast<double>(next64()));break;
        case 's':{const U32 at=next32();const std::string s=at?p.read_string(at,1<<20):"(null)";
            std::string spec_s=spec+"s";const int need=std::snprintf(nullptr,0,spec_s.c_str(),s.c_str());std::string r(std::size_t(need)+1,'\0');
            std::snprintf(r.data(),r.size(),spec_s.c_str(),s.c_str());r.resize(std::size_t(need));out+=r;continue;}
        default:unsupported(p,std::string("unsupported printf conversion %")+conv);
        }
        if(n<0)unsupported(p,"printf conversion failed");
        out.append(buffer,std::size_t(std::min<int>(n,int(sizeof buffer)-1)));
    }
    return out;
}

// ---- x87 stack access for the _CI* intrinsics ---------------------------
double x87_to_double(const FpState& f,unsigned logical) {
    const unsigned at=32+logical*16;const std::uint64_t mant=f.get64(at);const unsigned se=f.get16(at+8);
    const bool neg=se&0x8000u;const int exp=int(se&0x7fffu);double v;
    if(exp==0 && mant==0)v=0.0;
    else if(exp==0x7fff)v=(mant<<1)?std::nan(""):INFINITY;
    else v=std::ldexp(double(mant),exp-16383-63);
    return neg?-v:v;
}
void double_to_x87(FpState& f,unsigned logical,double v) {
    const unsigned at=32+logical*16;std::uint64_t mant=0;unsigned se=std::signbit(v)?0x8000u:0u;
    if(std::isnan(v)){se|=0x7fff;mant=0xc000000000000000ull;}
    else if(std::isinf(v)){se|=0x7fff;mant=0x8000000000000000ull;}
    else if(v!=0.0){int e=0;const double m=std::frexp(std::fabs(v),&e);mant=std::uint64_t(std::ldexp(m,64));se|=unsigned(e-1+16383);}
    f.put64(at,mant);f.put16(at+8,std::uint16_t(se));for(unsigned k=10;k<16;++k)f.bytes[at+k]=0;
}
void x87_pop(FpState& f) {
    const unsigned top=f.top();
    for(unsigned k=0;k<7;++k)std::copy_n(f.bytes.data()+32+(k+1)*16,16,f.bytes.data()+32+k*16);
    std::fill_n(f.bytes.data()+32+7*16,16,std::uint8_t(0));
    f.bytes[4]=std::uint8_t(f.bytes[4]&~(1u<<top));
    f.put16(2,std::uint16_t((f.get16(2)&~0x3800u)|(((top+1)&7u)<<11)));
}
void x87_require(Process& p,unsigned count) {
    const auto& f=p.cpu.fp;for(unsigned k=0;k<count;++k)if(!(f.bytes[4]&(1u<<((f.top()+k)&7u))))unsupported(p,"x87 intrinsic called with an empty register stack");
}

// ---- MSVC basic_string<char> (VC9 layout: alloc pad, 16-byte buffer, size, capacity)
constexpr U32 STR_BUF=4,STR_SIZE=20,STR_RES=24;
U32 str_data(Process& p,U32 self){return p.memory.load(self+STR_RES,32)>=16?p.memory.load(self+STR_BUF,32):self+STR_BUF;}
std::string str_value(Process& p,U32 self){return std::string(reinterpret_cast<const char*>(read_bytes(p,str_data(p,self),p.memory.load(self+STR_SIZE,32)).data()),p.memory.load(self+STR_SIZE,32));}
void str_init(Process& p,U32 self){p.memory.store(self+STR_SIZE,0,32);p.memory.store(self+STR_RES,15,32);p.memory.store(self+STR_BUF,0,8);}
void str_assign(Process& p,U32 self,const std::string& s) {
    const U32 res=p.memory.load(self+STR_RES,32);
    if(s.size()<=15) {
        if(res>=16){const U32 old=p.memory.load(self+STR_BUF,32);std::vector<std::uint8_t> v(s.begin(),s.end());v.push_back(0);write_bytes(p,self+STR_BUF,v);guest_free(p,old);}
        else write_cstr(p,self+STR_BUF,s);
        p.memory.store(self+STR_RES,15,32);
    } else if(res>=s.size()) write_cstr(p,p.memory.load(self+STR_BUF,32),s);
    else {
        const U32 block=guest_strdup(p,s);if(res>=16)guest_free(p,p.memory.load(self+STR_BUF,32));
        p.memory.store(self+STR_BUF,block,32);p.memory.store(self+STR_RES,U32(s.size()),32);
    }
    p.memory.store(self+STR_SIZE,U32(s.size()),32);
}
void str_destroy(Process& p,U32 self){if(p.memory.load(self+STR_RES,32)>=16)guest_free(p,p.memory.load(self+STR_BUF,32));str_init(p,self);}

std::FILE* host_file(Process& p,U32 f) {
    auto& c=crt(p);
    if(f==c.iob+32 || f==c.iob+64)return stderr;
    auto it=c.files.find(f);if(it==c.files.end())unsupported(p,"unknown guest FILE "+hex(f));return it->second;
}
int compare_bytes(const std::string& a,const std::string& b){const int r=std::memcmp(a.data(),b.data(),std::min(a.size(),b.size()));if(r)return r<0?-1:1;return a.size()<b.size()?-1:a.size()>b.size()?1:0;}
std::uint64_t filetime_from_system(std::chrono::system_clock::time_point t){return std::uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count())*10u+116444736000000000ull;}
}

U32 guest_heap_alloc(Process& p,U32 size){return guest_malloc(p,size);}
void guest_heap_free(Process& p,U32 address){guest_free(p,address);}
// Restores a VC _JUMP_BUFFER (as filled by _setjmp3) and resumes there.
void guest_longjmp(Process& q,U32 b,U32 value){
    q.cpu.r[EBP]=q.memory.load(b,32);q.cpu.r[EBX]=q.memory.load(b+4,32);q.cpu.r[EDI]=q.memory.load(b+8,32);q.cpu.r[ESI]=q.memory.load(b+12,32);
    const U32 esp=q.memory.load(b+16,32),eip=q.memory.load(b+20,32);q.memory.store(q.cpu.fs_base,q.memory.load(b+24,32),32);
    q.cpu.r[ESP]=esp;q.cpu.eip=eip;q.cpu.r[EAX]=value?value:1u;q.redirect();
}
void guest_signal_event(Process& p,U32 handle){auto& s=crt(p);auto it=s.events.find(handle);if(it!=s.events.end())it->second.signaled=true;}
// -1: not an event; 0: unsignaled; 1: signaled (auto-reset events are consumed when consume is set).
int guest_event_poll(Process& p,U32 handle,bool consume){auto& s=crt(p);auto it=s.events.find(handle);if(it==s.events.end())return -1;if(!it->second.signaled)return 0;if(consume && !it->second.manual)it->second.signaled=false;return 1;}
void install_crt(Process& p) {
    p.state().crt=std::make_shared<CrtState>();
    p.memory.reserve(CrtState::heap_base,CrtState::heap_size);
    auto k=[&](const std::string& name,unsigned n,std::function<U32(Process&)> f){p.register_api("kernel32.dll",name,n,std::move(f));};
    auto c=[&](const std::string& name,unsigned n,std::function<U32(Process&)> f){p.register_api("msvcr90.dll",name,n,std::move(f),true);};
    auto thiscall=[&](const std::string& dll,const std::string& name,unsigned n,std::function<U32(Process&)> f){p.register_api(dll,name,n,std::move(f));};

    // ---- KERNEL32 -------------------------------------------------------
    k("GetSystemTimeAsFileTime",1,[](auto& q){const auto t=filetime_from_system(std::chrono::system_clock::now());q.memory.store(arg(q,0),U32(t),32);q.memory.store(arg(q,0)+4,U32(t>>32),32);return 0u;});
    k("QueryPerformanceCounter",1,[](auto& q){const auto t=std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()/100);q.memory.store(arg(q,0),U32(t),32);q.memory.store(arg(q,0)+4,U32(t>>32),32);return 1u;});
    k("QueryPerformanceFrequency",1,[](auto& q){q.memory.store(arg(q,0),10000000u,32);q.memory.store(arg(q,0)+4,0,32);return 1u;});
    k("IsDebuggerPresent",0,[](auto&){return 0u;});
    k("SetUnhandledExceptionFilter",1,[](auto&){return 0u;});
    k("UnhandledExceptionFilter",1,[](auto& q)->U32{unsupported(q,"guest raised an unhandled exception (UnhandledExceptionFilter)");});
    k("DebugBreak",0,[](auto& q)->U32{throw GuestFault(FaultKind::breakpoint,q.cpu.eip,"guest DebugBreak()");});
    k("InterlockedCompareExchange",3,[](auto& q){auto g=q.memory.lock();const U32 at=arg(q,0),old=q.memory.load(at,32);if(old==arg(q,2))q.memory.store(at,arg(q,1),32);return old;});
    k("lstrlenA",1,[](auto& q){return arg(q,0)?U32(q.read_string(arg(q,0),1<<20).size()):0u;});
    k("lstrcpyA",2,[](auto& q){write_cstr(q,arg(q,0),q.read_string(arg(q,1),1<<20));return arg(q,0);});
    k("lstrcpynA",3,[](auto& q){const U32 n=arg(q,2);if(!n)return arg(q,0);auto s=q.read_string(arg(q,1),1<<20);if(s.size()>n-1)s.resize(n-1);write_cstr(q,arg(q,0),s);return arg(q,0);});
    k("lstrcatA",2,[](auto& q){write_cstr(q,arg(q,0),q.read_string(arg(q,0),1<<20)+q.read_string(arg(q,1),1<<20));return arg(q,0);});
    k("lstrcmpA",2,[](auto& q){return U32(compare_bytes(q.read_string(arg(q,0),1<<20),q.read_string(arg(q,1),1<<20)));});
    k("IsDBCSLeadByte",1,[](auto& q){return sjis_lead(q,arg(q,0)&0xffu)?1u:0u;});
    k("Sleep",1,[](auto& q){std::this_thread::sleep_for(std::chrono::milliseconds(std::min<U32>(arg(q,0),1000)));return 0u;});
    k("GlobalMemoryStatus",1,[](auto& q){const U32 at=arg(q,0);const std::array<U32,8> v{32,10,512u<<20,384u<<20,1024u<<20,768u<<20,2047u<<20,1500u<<20};for(unsigned n=0;n<8;++n)q.memory.store(at+n*4,v[n],32);return 0u;});
    k("GlobalMemoryStatusEx",1,[](auto& q){const U32 at=arg(q,0);if(q.memory.load(at,32)!=64){q.set_error(87);return 0u;}
        q.memory.store(at+4,10,32);const std::array<std::uint64_t,7> v{2ull<<30,1536ull<<20,4ull<<30,3ull<<30,2047ull<<20,1800ull<<20,0};
        for(unsigned n=0;n<7;++n){q.memory.store(at+8+n*8,U32(v[n]),32);q.memory.store(at+12+n*8,U32(v[n]>>32),32);}return 1u;});
    k("GetDiskFreeSpaceExA",4,[](auto& q){const std::uint64_t free_bytes=8ull<<30,total=64ull<<30;for(U32 at:{arg(q,1),arg(q,3)})if(at){q.memory.store(at,U32(free_bytes),32);q.memory.store(at+4,U32(free_bytes>>32),32);}
        if(arg(q,2)){q.memory.store(arg(q,2),U32(total),32);q.memory.store(arg(q,2)+4,U32(total>>32),32);}return 1u;});
    k("SystemTimeToFileTime",2,[](auto& q){
        const U32 s=arg(q,0);std::tm tm{};tm.tm_year=int(q.memory.load(s,16))-1900;tm.tm_mon=int(q.memory.load(s+2,16))-1;tm.tm_mday=int(q.memory.load(s+6,16));
        tm.tm_hour=int(q.memory.load(s+8,16));tm.tm_min=int(q.memory.load(s+10,16));tm.tm_sec=int(q.memory.load(s+12,16));
#ifdef _WIN32
        const auto seconds=_mkgmtime(&tm);
#else
        const auto seconds=timegm(&tm);
#endif
        const std::uint64_t t=(std::uint64_t(seconds)*1000u+q.memory.load(s+14,16))*10000u+116444736000000000ull;
        q.memory.store(arg(q,1),U32(t),32);q.memory.store(arg(q,1)+4,U32(t>>32),32);return 1u;});
    k("CreateEventA",4,[](auto& q){auto& s=crt(q);const U32 h=s.next_event;s.next_event+=4;s.events[h]={arg(q,1)!=0,arg(q,2)!=0};return h;});
    k("SetEvent",1,[](auto& q){auto& s=crt(q);auto it=s.events.find(arg(q,0));if(it==s.events.end()){q.set_error(6);return 0u;}it->second.signaled=true;return 1u;});
    k("ResetEvent",1,[](auto& q){auto& s=crt(q);auto it=s.events.find(arg(q,0));if(it==s.events.end()){q.set_error(6);return 0u;}it->second.signaled=false;return 1u;});
    k("WaitForMultipleObjects",4,[](auto& q){
        auto& s=crt(q);const U32 count=arg(q,0),handles=arg(q,1),all=arg(q,2),timeout=arg(q,3);
        if(!count || count>64){q.set_error(87);return 0xffffffffu;}
        std::vector<CrtState::Event*> list;for(U32 n=0;n<count;++n){auto it=s.events.find(q.memory.load(handles+n*4,32));if(it==s.events.end())unsupported(q,"WaitForMultipleObjects on a non-event handle");list.push_back(&it->second);}
        auto consume=[&](CrtState::Event* e){if(!e->manual)e->signaled=false;};
        if(all){if(std::all_of(list.begin(),list.end(),[](auto* e){return e->signaled;})){for(auto* e:list)consume(e);return 0u;}}
        else for(U32 n=0;n<count;++n)if(list[n]->signaled){consume(list[n]);return n;}
        // Single guest thread: nothing else can signal these events while we wait.
        if(timeout==0xffffffffu)unsupported(q,"infinite wait on unsignaled events with no other guest thread");
        std::this_thread::sleep_for(std::chrono::milliseconds(std::min<U32>(timeout,1000)));return 0x102u;});

    // ---- USER32 string helpers (no window state involved) -----------------
    // wsprintfA is cdecl; wvsprintfA is stdcall. Both cap output at 1024 bytes.
    p.register_api("user32.dll","wsprintfA",2,[](auto& q){auto r=format(q,q.read_string(arg(q,1),1<<20),q.cpu.r[ESP]+12);if(r.size()>1023)r.resize(1023);write_cstr(q,arg(q,0),r);return U32(r.size());},true);
    p.register_api("user32.dll","wvsprintfA",3,[](auto& q){auto r=format(q,q.read_string(arg(q,1),1<<20),arg(q,2));if(r.size()>1023)r.resize(1023);write_cstr(q,arg(q,0),r);return U32(r.size());});
    p.register_api("user32.dll","CharNextA",1,[](auto& q){const U32 at=arg(q,0);const U32 b=q.memory.load(at,8);if(!b)return at;if(sjis_lead(q,b) && q.memory.load(at+1,8))return at+2;return at+1;});
    p.register_api("user32.dll","CharPrevA",2,[](auto& q){const U32 start=arg(q,0),current=arg(q,1);if(current<=start)return start;
        const auto s=q.read_string(start,1<<20);U32 previous=start;for(auto at:mb_starts(q,s)){if(start+U32(at)>=current)break;previous=start+U32(at);}return previous;});
    p.register_api("user32.dll","CharLowerBuffA",2,[](auto& q){const U32 at=arg(q,0),n=arg(q,1);auto v=read_bytes(q,at,n);
        for(std::size_t k=0;k<v.size();++k){if(sjis_lead(q,v[k])){++k;continue;}if(v[k]>='A' && v[k]<='Z')v[k]=std::uint8_t(v[k]+32);}write_bytes(q,at,v);return n;});

    // ---- WINMM timers ----------------------------------------------------
    auto mm=[&](const std::string& name,unsigned n,std::function<U32(Process&)> f){p.register_api("winmm.dll",name,n,std::move(f));};
    mm("timeGetTime",0,[](auto& q){return U32(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-q.state().clock_start).count());});
    mm("timeBeginPeriod",1,[](auto&){return 0u;});
    mm("timeEndPeriod",1,[](auto&){return 0u;});
    // ---- Audio: temporarily a machine with no audio devices. The game's
    // documented no-device paths run until a real audio backend lands.

    // ---- OLE32 / COMCTL32 process initialisation ------------------------
    p.register_api("ole32.dll","CoInitialize",1,[](auto&){return 0u;});
    p.register_api("ole32.dll","CoUninitialize",0,[](auto&){return 0u;});
    p.register_api("comctl32.dll","#17",0,[](auto&){return 0u;});   // InitCommonControls
    // Used only by the system-information dump to list adapters; rendering
    // is DirectDraw. NULL means "no Direct3D 9" and the dump records zero.
    p.register_api("d3d9.dll","Direct3DCreate9",1,[](auto&){return 0u;});
    // No DirectInput yet: keyboard/mouse arrive as window messages.
    p.register_api("dinput8.dll","DirectInput8Create",5,[](auto& q){if(arg(q,3))q.memory.store(arg(q,3),0,32);return 0x80004005u;});  // E_FAIL
    // Single-instance probe: no other guest process exists.
    p.register_api("user32.dll","FindWindowA",2,[](auto&){return 0u;});

    // ---- ADVAPI32 registry: an empty registry. Titles that probe for their
    // install keys take their documented "not installed here" fallback.
    auto reg=[&](const std::string& name,unsigned n,std::function<U32(Process&)> f){p.register_api("advapi32.dll",name,n,std::move(f));};
    reg("RegOpenKeyExA",5,[](auto& q){if(arg(q,4))q.memory.store(arg(q,4),0,32);return 2u;});
    reg("RegQueryValueExA",6,[](auto&){return 6u;});
    reg("RegSetValueExA",6,[](auto&){return 6u;});
    reg("RegCloseKey",1,[](auto&){return 6u;});

    // ---- SHELL32: special folders live under the data root --------------
    p.register_api("shell32.dll","SHGetSpecialFolderPathA",4,[](auto& q){
        const U32 csidl=arg(q,2)&0xffu;std::string sub;
        switch(csidl){case 5:sub="Documents";break;case 0x1a:sub="AppData";break;case 0x1c:sub="LocalAppData";break;case 0x23:sub="CommonAppData";break;default:return 0u;}
        // Real special folders always exist; create ours when writes are on.
        if(q.options.allow_file_write){std::error_code ec;std::filesystem::create_directories(q.options.data_root/"WinRecompUser"/sub,ec);}
        write_cstr(q,arg(q,1),"C:\\WinRecomp\\WinRecompUser\\"+sub);return 1u;});

    // ---- SHLWAPI: Shift-JIS aware path helpers ---------------------------
    auto last_separator=[](Process& q,const std::string& s)->std::size_t{std::size_t r=std::string::npos;for(auto at:mb_starts(q,s))if(s[at]=='\\' || s[at]=='/')r=at;return r;};
    auto ends_with_separator=[last_separator](Process& q,const std::string& s){const auto at=last_separator(q,s);return !s.empty() && at==s.size()-1;};
    auto exists=[](Process& q,const std::string& s,bool directory){try{const auto path=guest_file_path(q,s);return directory?std::filesystem::is_directory(path):std::filesystem::exists(path);}catch(const std::exception&){return false;}};
    auto sh=[&](const std::string& name,unsigned n,std::function<U32(Process&)> f){p.register_api("shlwapi.dll",name,n,std::move(f));};
    sh("PathAddBackslashA",1,[ends_with_separator](auto& q){auto s=q.read_string(arg(q,0),260);if(!ends_with_separator(q,s)){if(s.size()>=259)return 0u;s+='\\';write_cstr(q,arg(q,0),s);}return arg(q,0)+U32(s.size());});
    sh("PathAppendA",2,[ends_with_separator](auto& q){auto s=q.read_string(arg(q,0),260);auto more=q.read_string(arg(q,1),260);
        while(!more.empty() && (more.front()=='\\' || more.front()=='/'))more.erase(more.begin());if(!s.empty() && !ends_with_separator(q,s))s+='\\';s+=more;if(s.size()>=260)return 0u;write_cstr(q,arg(q,0),s);return 1u;});
    sh("PathRemoveFileSpecA",1,[last_separator](auto& q){auto s=q.read_string(arg(q,0),260);const auto at=last_separator(q,s);if(at==std::string::npos){if(s.empty())return 0u;write_cstr(q,arg(q,0),"");return 1u;}
        const auto keep=(at==2 && s.size()>1 && s[1]==':')?at+1:at;s.resize(keep);write_cstr(q,arg(q,0),s);return 1u;});
    sh("PathFileExistsA",1,[exists](auto& q){return exists(q,q.read_string(arg(q,0),260),false)?1u:0u;});
    sh("PathIsDirectoryA",1,[exists](auto& q){return exists(q,q.read_string(arg(q,0),260),true)?16u:0u;});

    // ---- MSVCR90: process startup and termination ----------------------
    auto& s=crt(p);
    p.register_data("msvcr90.dll","_adjust_fdiv",[](auto& q){auto& c=crt(q);if(!c.adjust_fdiv){c.adjust_fdiv=q.allocate_bytes(4);}return c.adjust_fdiv;});
    p.register_data("msvcr90.dll","_acmdln",[](auto& q){auto& c=crt(q);if(!c.acmdln){c.acmdln_value=q.put_string(q.options.command_line);c.acmdln=q.allocate_bytes(4);q.memory.store(c.acmdln,c.acmdln_value,32);}return c.acmdln;});
    (void)s;
    c("__set_app_type",1,[](auto&){return 0u;});
    c("__p__fmode",0,[](auto& q){auto& c=crt(q);if(!c.fmode)c.fmode=q.allocate_bytes(4);return c.fmode;});
    c("__p__commode",0,[](auto& q){auto& c=crt(q);if(!c.commode)c.commode=q.allocate_bytes(4);return c.commode;});
    c("__setusermatherr",1,[](auto&){return 0u;});
    c("_configthreadlocale",1,[](auto&){return 2u;});
    c("_encode_pointer",1,[](auto& q){return arg(q,0);});
    c("_decode_pointer",1,[](auto& q){return arg(q,0);});
    c("_lock",1,[](auto&){return 0u;});
    c("_unlock",1,[](auto&){return 0u;});
    c("_crt_debugger_hook",1,[](auto&){return 0u;});
    c("?_type_info_dtor_internal_method@type_info@@QAEXXZ",0,[](auto&){return 0u;});
    c("__getmainargs",5,[](auto& q){
        const U32 argv=q.allocate_bytes(8),env=q.allocate_bytes(4);q.memory.store(argv,q.put_string(q.options.image_name),32);
        q.memory.store(arg(q,0),1,32);q.memory.store(arg(q,1),argv,32);q.memory.store(arg(q,2),env,32);return 0u;});
    c("_initterm",2,[](auto& q){for(U32 at=arg(q,0),end=arg(q,1);at<end;at+=4){const U32 f=q.memory.load(at,32);if(f)q.callback(f,{},false);}return 0u;});
    c("_initterm_e",2,[](auto& q){for(U32 at=arg(q,0),end=arg(q,1);at<end;at+=4){const U32 f=q.memory.load(at,32);if(f){const U32 r=q.callback(f,{},false);if(r)return r;}}return 0u;});
    c("_onexit",1,[](auto& q){crt(q).onexit.push_back(arg(q,0));return arg(q,0);});
    c("__dllonexit",3,[](auto& q){crt(q).onexit.push_back(arg(q,0));return arg(q,0);});
    auto run_onexit=[](Process& q){auto& c=crt(q);while(!c.onexit.empty()){const U32 f=c.onexit.back();c.onexit.pop_back();q.callback(f,{},false);}};
    c("_cexit",0,[run_onexit](auto& q){run_onexit(q);return 0u;});
    c("exit",1,[run_onexit](auto& q){const U32 code=arg(q,0);run_onexit(q);q.exit(code);return 0u;});
    c("_exit",1,[](auto& q){q.exit(arg(q,0));return 0u;});
    c("_amsg_exit",1,[](auto& q)->U32{unsupported(q,"CRT runtime error _amsg_exit("+std::to_string(arg(q,0))+")");});
    c("_XcptFilter",2,[](auto&){return 0u;});
    c("_invoke_watson",5,[](auto& q)->U32{unsupported(q,"CRT invalid parameter (_invoke_watson)");});
    c("_invalid_parameter_noinfo",0,[](auto& q)->U32{unsupported(q,"CRT invalid parameter");});
    c("_purecall",0,[](auto& q)->U32{unsupported(q,"pure virtual function call");});
    c("?terminate@@YAXXZ",0,[](auto& q)->U32{unsupported(q,"std::terminate()");});
    c("_controlfp_s",3,[](auto& q){
        auto& f=q.cpu.fp;U32 cw=f.get16(0);const U32 value=arg(q,1),mask=arg(q,2);
        if(mask&0x30000u){const U32 pc=value&0x30000u;cw=(cw&~0x300u)|(pc==0x20000u?0u:pc==0x10000u?0x200u:0x300u);}
        if(mask&0x300u)cw=(cw&~0xc00u)|((value&0x300u)<<2);
        f.put16(0,std::uint16_t(cw|0x3fu));
        if(arg(q,0)){const U32 pc=(cw>>8)&3u,rc=(cw>>10)&3u;q.memory.store(arg(q,0),0x8001fu|(pc==0?0x20000u:pc==2?0x10000u:0u)|(rc<<8),32);}
        return 0u;});

    // ---- MSVCR90: heap ----------------------------------------------------
    c("malloc",1,[](auto& q){return guest_malloc(q,arg(q,0));});
    c("free",1,[](auto& q){guest_free(q,arg(q,0));return 0u;});
    c("??2@YAPAXI@Z",1,[](auto& q){const U32 a=guest_malloc(q,arg(q,0));if(!a)unsupported(q,"operator new: guest heap exhausted");return a;});
    c("??3@YAXPAX@Z",1,[](auto& q){guest_free(q,arg(q,0));return 0u;});
    c("??_V@YAXPAX@Z",1,[](auto& q){guest_free(q,arg(q,0));return 0u;});

    // ---- MSVCR90: memory and strings -------------------------------------
    c("memcpy",3,[](auto& q){guest_memmove(q,arg(q,0),arg(q,1),arg(q,2));return arg(q,0);});
    c("memset",3,[](auto& q){guest_memset(q,arg(q,0),std::uint8_t(arg(q,1)),arg(q,2));return arg(q,0);});
    c("memmove_s",4,[](auto& q){if(arg(q,3)>arg(q,1))return 34u;guest_memmove(q,arg(q,0),arg(q,2),arg(q,3));return 0u;});
    c("strstr",2,[](auto& q){const auto a=q.read_string(arg(q,0),1<<20),b=q.read_string(arg(q,1),1<<20);const auto n=a.find(b);return n==std::string::npos?0u:arg(q,0)+U32(n);});
    c("strncpy",3,[](auto& q){auto s=q.read_string(arg(q,1),1<<20);const U32 n=arg(q,2);std::vector<std::uint8_t> v(n,0);std::copy_n(s.begin(),std::min<std::size_t>(s.size(),n),v.begin());write_bytes(q,arg(q,0),v);return arg(q,0);});
    c("strncat",3,[](auto& q){auto s=q.read_string(arg(q,1),1<<20);if(s.size()>arg(q,2))s.resize(arg(q,2));write_cstr(q,arg(q,0),q.read_string(arg(q,0),1<<20)+s);return arg(q,0);});
    c("strncpy_s",4,[](auto& q){const U32 dest=arg(q,0),size=arg(q,1);if(!dest || !size)return 22u;auto s=q.read_string(arg(q,2),1<<20);const U32 count=arg(q,3);
        if(count!=0xffffffffu && s.size()>count)s.resize(count);if(s.size()>=size){if(count==0xffffffffu){s.resize(size-1);write_cstr(q,dest,s);return 80u;}q.memory.store(dest,0,8);return 34u;}write_cstr(q,dest,s);return 0u;});
    c("atoi",1,[](auto& q){return U32(std::atoi(q.read_string(arg(q,0),4096).c_str()));});
    c("isdigit",1,[](auto& q){const U32 v=arg(q,0);return v<256 && std::isdigit(int(v))?4u:0u;});
    c("isalpha",1,[](auto& q){const U32 v=arg(q,0);return v<128 && std::isalpha(int(v))?0x103u:0u;});
    c("isspace",1,[](auto& q){const U32 v=arg(q,0);return v<128 && std::isspace(int(v))?8u:0u;});
    c("toupper",1,[](auto& q){const U32 v=arg(q,0);return v<128?U32(std::toupper(int(v))):v;});
    c("tolower",1,[](auto& q){const U32 v=arg(q,0);return v<128?U32(std::tolower(int(v))):v;});
    c("_splitpath",5,[](auto& q){
        const auto path=q.read_string(arg(q,0),4096);std::string drive,dir,name,ext,rest=path;
        if(rest.size()>=2 && rest[1]==':'){drive=rest.substr(0,2);rest=rest.substr(2);}
        std::size_t slash=std::string::npos;for(auto at:mb_starts(q,rest))if(rest[at]=='\\' || rest[at]=='/')slash=at;
        if(slash!=std::string::npos){dir=rest.substr(0,slash+1);rest=rest.substr(slash+1);}
        const auto dot=rest.rfind('.');if(dot!=std::string::npos){ext=rest.substr(dot);rest=rest.substr(0,dot);}name=rest;
        const std::array<std::pair<U32,std::string*>,4> outs{{{arg(q,1),&drive},{arg(q,2),&dir},{arg(q,3),&name},{arg(q,4),&ext}}};
        for(auto& [at,value]:outs)if(at)write_cstr(q,at,*value);return 0u;});

    // ---- MSVCR90: multibyte (code page 932) ------------------------------
    c("_ismbblead",1,[](auto& q){return sjis_lead(q,arg(q,0)&0xffu)?4u:0u;});
    c("_ismbcdigit",1,[](auto& q){const U32 v=arg(q,0);return (v<256 && std::isdigit(int(v))) || (v>=0x824fu && v<=0x8258u)?1u:0u;});
    c("_mbschr",2,[](auto& q){const auto s=q.read_string(arg(q,0),1<<20);const U32 ch=arg(q,1);if(!ch)return arg(q,0)+U32(s.size());
        for(auto at:mb_starts(q,s))if(mb_char_at(q,s,at)==ch)return arg(q,0)+U32(at);return 0u;});
    c("_mbsrchr",2,[](auto& q){const auto s=q.read_string(arg(q,0),1<<20);const U32 ch=arg(q,1);if(!ch)return arg(q,0)+U32(s.size());U32 found=0;
        for(auto at:mb_starts(q,s))if(mb_char_at(q,s,at)==ch)found=arg(q,0)+U32(at);return found;});
    c("_mbsstr",2,[](auto& q){const auto a=q.read_string(arg(q,0),1<<20),b=q.read_string(arg(q,1),1<<20);if(b.empty())return arg(q,0);
        for(auto at:mb_starts(q,a))if(a.compare(at,b.size(),b)==0)return arg(q,0)+U32(at);return 0u;});
    c("_mbscmp",2,[](auto& q){return U32(compare_bytes(q.read_string(arg(q,0),1<<20),q.read_string(arg(q,1),1<<20)));});
    c("_mbsnbcmp",3,[](auto& q){auto a=q.read_string(arg(q,0),1<<20),b=q.read_string(arg(q,1),1<<20);const U32 n=arg(q,2);if(a.size()>n)a.resize(n);if(b.size()>n)b.resize(n);return U32(compare_bytes(a,b));});
    c("_mbsnbcpy",3,[](auto& q){auto s=q.read_string(arg(q,1),1<<20);const U32 n=arg(q,2);std::vector<std::uint8_t> v(n,0);std::copy_n(s.begin(),std::min<std::size_t>(s.size(),n),v.begin());write_bytes(q,arg(q,0),v);return arg(q,0);});

    // ---- MSVCR90: formatted output ---------------------------------------
    c("sprintf",2,[](auto& q){const auto r=format(q,q.read_string(arg(q,1),1<<20),q.cpu.r[ESP]+12);write_cstr(q,arg(q,0),r);return U32(r.size());});
    c("vsprintf",3,[](auto& q){const auto r=format(q,q.read_string(arg(q,1),1<<20),arg(q,2));write_cstr(q,arg(q,0),r);return U32(r.size());});
    c("sprintf_s",3,[](auto& q){const auto r=format(q,q.read_string(arg(q,2),1<<20),q.cpu.r[ESP]+16);if(r.size()>=arg(q,1)){if(arg(q,1))q.memory.store(arg(q,0),0,8);return 0xffffffffu;}write_cstr(q,arg(q,0),r);return U32(r.size());});
    c("_snprintf_s",4,[](auto& q){auto r=format(q,q.read_string(arg(q,3),1<<20),q.cpu.r[ESP]+20);const U32 size=arg(q,1),count=arg(q,2);
        if(!size)return 0xffffffffu;bool truncated=false;if(count!=0xffffffffu && r.size()>count){r.resize(count);truncated=true;}
        if(r.size()>=size){if(count!=0xffffffffu){q.memory.store(arg(q,0),0,8);return 0xffffffffu;}r.resize(size-1);truncated=true;}
        write_cstr(q,arg(q,0),r);return truncated?0xffffffffu:U32(r.size());});
    c("fprintf",2,[](auto& q){const auto r=format(q,q.read_string(arg(q,1),1<<20),q.cpu.r[ESP]+12);auto* f=host_file(q,arg(q,0));std::fwrite(r.data(),1,r.size(),f);return U32(r.size());});

    // ---- MSVCR90: stdio --------------------------------------------------
    c("__iob_func",0,[](auto& q){auto& c=crt(q);if(!c.iob)c.iob=q.allocate_bytes(3*32);return c.iob;});
    c("fopen",2,[](auto& q){
        const auto name=q.read_string(arg(q,0),4096),mode=q.read_string(arg(q,1),16);
        const bool writes=mode.find_first_of("wa+")!=std::string::npos;
        if(writes && !q.options.allow_file_write)return 0u;
        std::filesystem::path path;try{path=guest_file_path(q,name);}catch(const GuestFault&){return 0u;}
        std::string host_mode;for(char ch:mode)if(std::strchr("rwab+",ch))host_mode+=ch;if(host_mode.find('b')==std::string::npos)host_mode+='b';
#ifdef _WIN32
        std::FILE* f=_wfopen(path.c_str(),std::wstring(host_mode.begin(),host_mode.end()).c_str());
#else
        std::FILE* f=std::fopen(path.c_str(),host_mode.c_str());
#endif
        if(!f)return 0u;const U32 token=q.allocate_small(32);crt(q).files[token]=f;return token;});
    c("fclose",1,[](auto& q){auto& c=crt(q);auto it=c.files.find(arg(q,0));if(it==c.files.end())return 0xffffffffu;std::fclose(it->second);c.files.erase(it);return 0u;});
    c("fread",4,[](auto& q){const U32 size=arg(q,1),count=arg(q,2);if(!size || !count)return 0u;const std::uint64_t total=std::uint64_t(size)*count;if(total>256u<<20)unsupported(q,"oversized fread");
        std::vector<std::uint8_t> v(static_cast<std::size_t>(total));const auto got=std::fread(v.data(),1,v.size(),host_file(q,arg(q,3)));v.resize(got);write_bytes(q,arg(q,0),v);return U32(got/size);});
    c("fseek",3,[](auto& q){return std::fseek(host_file(q,arg(q,0)),long(std::bit_cast<std::int32_t>(arg(q,1))),int(arg(q,2)))?0xffffffffu:0u;});
    c("_fseeki64",4,[](auto& q){const auto off=std::bit_cast<std::int64_t>(std::uint64_t(arg(q,1))|(std::uint64_t(arg(q,2))<<32));
#ifdef _WIN32
        return _fseeki64(host_file(q,arg(q,0)),off,int(arg(q,3)))?0xffffffffu:0u;
#else
        return fseeko(host_file(q,arg(q,0)),off,int(arg(q,3)))?0xffffffffu:0u;
#endif
    });
    c("ftell",1,[](auto& q){return U32(std::ftell(host_file(q,arg(q,0))));});
    c("remove",1,[](auto& q){if(!q.options.allow_file_write)return 0xffffffffu;try{return std::filesystem::remove(guest_file_path(q,q.read_string(arg(q,0),4096)))?0u:0xffffffffu;}catch(const std::exception&){return 0xffffffffu;}});
    c("_access",2,[](auto& q){try{return std::filesystem::exists(guest_file_path(q,q.read_string(arg(q,0),4096)))?0u:0xffffffffu;}catch(const std::exception&){return 0xffffffffu;}});

    // ---- MSVCR90: misc ---------------------------------------------------
    c("_time64",1,[](auto& q){const std::uint64_t t=std::uint64_t(std::time(nullptr));if(arg(q,0)){q.memory.store(arg(q,0),U32(t),32);q.memory.store(arg(q,0)+4,U32(t>>32),32);}q.cpu.r[EDX]=U32(t>>32);return U32(t);});
    c("srand",1,[](auto& q){crt(q).rand_state=arg(q,0);return 0u;});
    c("rand",0,[](auto& q){auto& r=crt(q).rand_state;r=r*214013u+2531011u;return (r>>16)&0x7fffu;});
    c("qsort",4,[](auto& q){
        const U32 base=arg(q,0),count=arg(q,1),width=arg(q,2),compare=arg(q,3);if(count<2 || !width)return 0u;
        std::vector<std::vector<std::uint8_t>> items;for(U32 n=0;n<count;++n)items.push_back(read_bytes(q,base+n*width,width));
        const U32 scratch=guest_malloc(q,width*2);
        std::stable_sort(items.begin(),items.end(),[&](const auto& a,const auto& b){write_bytes(q,scratch,a);write_bytes(q,scratch+width,b);
            return std::bit_cast<std::int32_t>(q.callback(compare,std::array<U32,2>{scratch,scratch+width},false))<0;});
        guest_free(q,scratch);for(U32 n=0;n<count;++n)write_bytes(q,base+n*width,items[n]);return 0u;});
    // _setjmp3(jmp_buf, count, ...) and longjmp: the VC _JUMP_BUFFER layout.
    c("_setjmp3",2,[](auto& q){
        const U32 b=arg(q,0);const U32 esp=q.cpu.r[ESP];
        const std::array<U32,9> v{q.cpu.r[EBP],q.cpu.r[EBX],q.cpu.r[EDI],q.cpu.r[ESI],esp+4,q.memory.load(esp,32),q.memory.load(q.cpu.fs_base,32),0xffffffffu,0x56433230u};
        for(unsigned n=0;n<v.size();++n)q.memory.store(b+n*4,v[n],32);return 0u;});
    c("longjmp",2,[](auto& q){guest_longjmp(q,arg(q,0),arg(q,1));return 0u;});

    // ---- MSVCR90: x87 intrinsics (argument and result on the FP stack) ----
    auto unary=[&](const std::string& name,double(*fn)(double)){c(name,0,[fn](auto& q){x87_require(q,1);double_to_x87(q.cpu.fp,0,fn(x87_to_double(q.cpu.fp,0)));return 0u;});};
    unary("_CIsin",[](double v){return std::sin(v);});
    unary("_CIcos",[](double v){return std::cos(v);});
    unary("_CIsqrt",[](double v){return std::sqrt(v);});
    unary("_CIlog10",[](double v){return std::log10(v);});
    c("_CIpow",0,[](auto& q){x87_require(q,2);const double y=x87_to_double(q.cpu.fp,0),x=x87_to_double(q.cpu.fp,1);double_to_x87(q.cpu.fp,1,std::pow(x,y));x87_pop(q.cpu.fp);return 0u;});

    // ---- MSVCR90: C++ exceptions ----------------------------------------
    c("_CxxThrowException",2,[](auto& q)->U32{
        std::string type="<unknown>";
        try{const U32 info=arg(q,1);if(info){const U32 array=q.memory.load(info+12,32);const U32 first=q.memory.load(array+4,32);const U32 td=q.memory.load(first+4,32);type=q.read_string(td+8,256);}}catch(const std::exception&){}
        unsupported(q,"guest C++ exception thrown ("+type+"); C++ unwinding is not implemented yet");});
    // std::exception: { vfptr, const char* what, int doFree }.
    auto vtable=[](Process& q){auto& c=crt(q);if(!c.exception_vtable){c.exception_vtable=q.allocate_bytes(12)+4;
        q.memory.store(c.exception_vtable,q.resolve("msvcr90.dll","<std::exception scalar deleting destructor>"),32);
        q.memory.store(c.exception_vtable+4,q.resolve("msvcr90.dll","?what@exception@std@@UBEPBDXZ"),32);}return c.exception_vtable;};
    thiscall("msvcr90.dll","?what@exception@std@@UBEPBDXZ",0,[](auto& q){const U32 w=q.memory.load(q.cpu.r[ECX]+4,32);if(w)return w;auto& c=crt(q);static U32 unknown=0;if(!unknown)unknown=q.put_string("Unknown exception");(void)c;return unknown;});
    thiscall("msvcr90.dll","??0exception@std@@QAE@XZ",0,[vtable](auto& q){const U32 self=q.cpu.r[ECX];q.memory.store(self,vtable(q),32);q.memory.store(self+4,0,32);q.memory.store(self+8,0,32);return self;});
    thiscall("msvcr90.dll","??0exception@std@@QAE@ABQBD@Z",1,[vtable](auto& q){const U32 self=q.cpu.r[ECX];const U32 text=q.memory.load(arg(q,0),32);q.memory.store(self,vtable(q),32);
        q.memory.store(self+4,text?guest_strdup(q,q.read_string(text,1<<16)):0u,32);q.memory.store(self+8,text?1u:0u,32);return self;});
    thiscall("msvcr90.dll","??0exception@std@@QAE@ABV01@@Z",1,[vtable](auto& q){const U32 self=q.cpu.r[ECX],other=arg(q,0);q.memory.store(self,vtable(q),32);
        const U32 w=q.memory.load(other+4,32),own=q.memory.load(other+8,32);q.memory.store(self+4,(w && own)?guest_strdup(q,q.read_string(w,1<<16)):w,32);q.memory.store(self+8,(w && own)?1u:0u,32);return self;});
    auto destroy_exception=[](Process& q,U32 self){if(q.memory.load(self+8,32))guest_free(q,q.memory.load(self+4,32));q.memory.store(self+4,0,32);q.memory.store(self+8,0,32);};
    thiscall("msvcr90.dll","??1exception@std@@UAE@XZ",0,[destroy_exception](auto& q){destroy_exception(q,q.cpu.r[ECX]);return 0u;});
    thiscall("msvcr90.dll","<std::exception scalar deleting destructor>",1,[destroy_exception](auto& q){const U32 self=q.cpu.r[ECX];destroy_exception(q,self);if(arg(q,0)&1u)guest_free(q,self);return self;});

    // ---- MSVCP90: std::basic_string<char> -------------------------------
    const std::string S="?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@";
    thiscall("msvcp90.dll","??0"+S+"QAE@XZ",0,[](auto& q){str_init(q,q.cpu.r[ECX]);return q.cpu.r[ECX];});
    thiscall("msvcp90.dll","??0"+S+"QAE@PBD@Z",1,[](auto& q){const U32 self=q.cpu.r[ECX];str_init(q,self);str_assign(q,self,q.read_string(arg(q,0),1<<20));return self;});
    thiscall("msvcp90.dll","??0"+S+"QAE@ABV01@@Z",1,[](auto& q){const U32 self=q.cpu.r[ECX];str_init(q,self);str_assign(q,self,str_value(q,arg(q,0)));return self;});
    thiscall("msvcp90.dll","??1"+S+"QAE@XZ",0,[](auto& q){str_destroy(q,q.cpu.r[ECX]);return 0u;});
    thiscall("msvcp90.dll","??4"+S+"QAEAAV01@PBD@Z",1,[](auto& q){str_assign(q,q.cpu.r[ECX],q.read_string(arg(q,0),1<<20));return q.cpu.r[ECX];});
    thiscall("msvcp90.dll","??4"+S+"QAEAAV01@ABV01@@Z",1,[](auto& q){const U32 self=q.cpu.r[ECX];if(arg(q,0)!=self)str_assign(q,self,str_value(q,arg(q,0)));return self;});
    thiscall("msvcp90.dll","??Y"+S+"QAEAAV01@PBD@Z",1,[](auto& q){const U32 self=q.cpu.r[ECX];str_assign(q,self,str_value(q,self)+q.read_string(arg(q,0),1<<20));return self;});
    thiscall("msvcp90.dll","?clear@"+S+"QAEXXZ",0,[](auto& q){const U32 self=q.cpu.r[ECX];q.memory.store(self+STR_SIZE,0,32);q.memory.store(str_data(q,self),0,8);return 0u;});
    thiscall("msvcp90.dll","??A"+S+"QAEAADI@Z",1,[](auto& q){const U32 self=q.cpu.r[ECX];return str_data(q,self)+arg(q,0);});
    const std::string T="DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@0@";
    p.register_api("msvcp90.dll","??$?M"+T+"0@Z",2,[](auto& q){return compare_bytes(str_value(q,arg(q,0)),str_value(q,arg(q,1)))<0?1u:0u;},true);
    p.register_api("msvcp90.dll","??$?8"+T+"PBD@Z",2,[](auto& q){return str_value(q,arg(q,0))==q.read_string(arg(q,1),1<<20)?1u:0u;},true);
    p.register_api("msvcp90.dll","??$?9"+T+"PBD@Z",2,[](auto& q){return str_value(q,arg(q,0))!=q.read_string(arg(q,1),1<<20)?1u:0u;},true);
}
}
